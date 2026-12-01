// SPDX-License-Identifier: GPL-2.0-or-later
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <fstream>
#include <mutex>
#include <optional>
#include <system_error>
#include <thread>
#include <utility>
#ifndef _WIN32
#include <fcntl.h>
#include <sys/file.h>
#endif
#include "main/host.h"
#include "orbis/common/io_file.h"
#include "orbis/common/path_util.h"
#include "orbis/internals/libs.h"
#include "present/trophy_toast.h"
#include "ui/trophies.h"

namespace {
using namespace Gow3::Trophies;
constexpr int kContext = 1, kHandle = 1;
constexpr u64 kPlatinum = u64{1} << PlatinumId, kNonPlatinum = ((u64{1} << Count) - 1) & ~kPlatinum;
constexpr u64 kUnavailable = ~u64{0};
constexpr s32 kInvalidArgument = s32(0x80551604), kInvalidHandle = s32(0x80551608),
              kInvalidContext = s32(0x80551609), kInvalidTrophy = s32(0x8055160A),
              kAlreadyUnlocked = s32(0x8055160C), kPlatinumCannotUnlock = s32(0x8055160D),
              kBrokenData = s32(0x80551611);
std::mutex progress_mutex;
std::condition_variable_any progress_changed;
u64 known_progress{}, pending_progress{}, pending_toasts{};
bool retry_progress{}, stopping{};
std::atomic<u64> published_progress{kUnavailable};
std::jthread retry_thread;

// The lock is on a separate file so replacing trophies.txt cannot change the lock's identity.
class ProgressLock {
public:
    explicit ProgressLock(const std::filesystem::path& path) {
#ifdef _WIN32
        handle = CreateFileW(path.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
#else
        fd = open(path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0644);
        if (fd >= 0 && flock(fd, LOCK_EX | LOCK_NB) != 0) {
            close(fd);
            fd = -1;
        }
#endif
    }
    ProgressLock(const ProgressLock&) = delete;
    ProgressLock& operator=(const ProgressLock&) = delete;
    ~ProgressLock() {
#ifdef _WIN32
        if (*this) CloseHandle(handle);
#else
        if (*this) close(fd);
#endif
    }
    explicit operator bool() const {
#ifdef _WIN32
        return handle != INVALID_HANDLE_VALUE;
#else
        return fd >= 0;
#endif
    }
private:
#ifdef _WIN32
    HANDLE handle;
#else
    int fd;
#endif
};

std::optional<u64> LoadProgress(const std::filesystem::path& path) {
    std::ifstream file(path, std::ios::binary);
    if (!file) {
        std::error_code ec;
        if (!std::filesystem::exists(path, ec) && !ec) return 0;
        return std::nullopt;
    }
    u64 bits = 0;
    for (std::string token; file >> token;) {
        int id{};
        const auto end = token.data() + token.size();
        const auto [ptr, ec] = std::from_chars(token.data(), end, id);
        if (ec == std::errc{} && ptr == end && id >= 0 && id < Count) bits |= u64{1} << id;
        else if (static bool reported; !std::exchange(reported, true)) // progress_mutex held; the next unlock rewrites the file
            Gow3::Log("Ignoring '" + token + "' in saves/" + path.filename().string());
    }
    if (file.bad() || !file.eof()) return std::nullopt;
    return bits;
}

bool SaveProgress(const std::filesystem::path& path, u64 bits) {
    auto temp = path;
#ifdef _WIN32
    temp += L"." + std::to_wstring(GetCurrentProcessId()) + L".tmp";
#else
    temp += "." + std::to_string(getpid()) + ".tmp";
#endif
    std::string text;
    for (int id = 0; id < Count; ++id)
        if (bits & (u64{1} << id)) text += std::to_string(id) + '\n';
    bool written;
    { // on disk before the rename, so a power loss cannot leave an empty file over the progress
        const Common::FS::IOFile file(temp, Common::FS::FileAccessMode::Create);
        written = file.IsOpen() && file.WriteString(text) == text.size() && file.Commit();
    }
    if (written && Gow3::ReplaceFile(temp, path)) return true;
    std::error_code ec;
    std::filesystem::remove(temp, ec);
    return false;
}

std::optional<u64> LoadPending(const std::filesystem::path& dir) {
    std::error_code ec;
    u64 bits = 0;
    for (std::filesystem::directory_iterator it(dir, ec), end; !ec && it != end; it.increment(ec)) {
        const auto name = it->path().filename().native();
        if (name.empty() || name.size() > 2 || (name.size() == 2 && name.front() == '0')) continue;
        int id = 0;
        for (const auto c : name) {
            if (c < '0' || c > '9') { id = Count; break; }
            id = id * 10 + int(c - '0');
        }
        if (id < Count && it->is_regular_file(ec)) bits |= u64{1} << id;
        if (ec == std::errc::no_such_file_or_directory) ec.clear();
    }
    if (ec && ec != std::errc::no_such_file_or_directory) return std::nullopt;
    return bits;
}

u64 WithPlatinum(u64 bits) {
    return (bits & kNonPlatinum) == kNonPlatinum ? bits | kPlatinum : bits;
}

struct ProgressUpdate {
    std::optional<u64> bits;
    u64 toasts;
    bool duplicate, platinum;
};

ProgressUpdate UpdateProgress(u64 earned = 0) { // progress_mutex held by the caller
    const auto& dir = Common::FS::GetUserPath(Common::FS::PathType::SaveDataDir);
    const auto path = dir / "trophies.txt", recovery_path = dir / "trophies.pending", pending_dir = dir / "trophies.pending.d";
    std::error_code ec;
    if (earned || pending_progress) std::filesystem::create_directories(dir, ec);
    const ProgressLock lock(dir / "trophies.lock");

    // Read pending data first: another process writes the main file before removing any of it.
    const auto recovery = LoadProgress(recovery_path), journal = LoadPending(pending_dir), saved = LoadProgress(path);
    const bool progress_available = saved.has_value() && recovery.has_value() && journal.has_value();
    u64 durable = saved.value_or(0) | recovery.value_or(0) | journal.value_or(0);
    const u64 before = (progress_available ? durable : durable | known_progress) | pending_progress;
    const u64 added = WithPlatinum(before | earned) & ~before;
    const bool newly_earned = (earned & ~before) != 0;
    if (newly_earned) pending_toasts |= added;
    else if (pending_toasts) pending_toasts |= added & kPlatinum;
    pending_progress |= added;

    const u64 updated = WithPlatinum(durable | pending_progress);
    const bool committed = lock && progress_available && (updated == *saved || SaveProgress(path, updated));
    if (committed) {
        durable = updated;
        if (*recovery) std::filesystem::remove(recovery_path, ec);
        for (int id = 0; id < Count && *journal; ++id)
            if (*journal & (u64{1} << id)) std::filesystem::remove(pending_dir / std::to_string(id), ec);
    } else if (pending_progress & ~durable) {
        // One file per ID lets processes record distinct trophies without a shared lock. A concurrent write of
        // the same ID can only be removed after that ID is already in trophies.txt.
        std::filesystem::create_directories(pending_dir, ec);
        for (int id = 0; id < Count; ++id) {
            const u64 bit = u64{1} << id;
            if ((pending_progress & ~durable & bit) && SaveProgress(pending_dir / std::to_string(id), bit)) durable |= bit;
        }
    }
    pending_progress &= ~durable;
    known_progress = WithPlatinum((progress_available ? durable : durable | known_progress) | pending_progress);
    published_progress.store(progress_available ? known_progress : kUnavailable, std::memory_order_relaxed);
    const bool needs_retry = !progress_available || pending_progress || (!committed && *saved != updated);
    if (needs_retry && !retry_progress) {
        if (!saved) Gow3::Log("Cannot read saves/trophies.txt");
        else if (!recovery) Gow3::Log("Cannot read saves/trophies.pending");
        else if (!journal) Gow3::Log("Cannot read saves/trophies.pending.d");
        else Gow3::Log("Trophy progress is pending a write");
    }
    retry_progress = needs_retry;
    const u64 toasts = pending_toasts & durable;
    pending_toasts &= ~toasts;
    return {progress_available ? std::optional{known_progress} : std::nullopt, toasts,
            earned && !newly_earned, newly_earned && (added & kPlatinum)};
}

void ShowToasts(u64 bits) {
    for (int id = 0; id < Count && bits; ++id) {
        const u64 bit = u64{1} << id;
        if (id != PlatinumId && (bits & bit)) {
            Gow3::TrophyToast::Show(std::string(Get(id).name), DecodeIcon(id));
            bits &= ~bit;
        }
    }
    if (bits & kPlatinum) Gow3::TrophyToast::Show(std::string(Get(PlatinumId).name), DecodeIcon(PlatinumId));
}

void RetryProgress(std::stop_token stop) {
    using namespace std::chrono_literals;
    std::unique_lock lock(progress_mutex);
    while (progress_changed.wait(lock, stop, [] { return retry_progress; }) && !stop.stop_requested()) {
        if (progress_changed.wait_for(lock, stop, 1s, [] { return !retry_progress; }) || stop.stop_requested()) continue;
        const auto update = UpdateProgress();
        lock.unlock();
        ShowToasts(update.toasts);
        lock.lock();
    }
}

ProgressUpdate RefreshProgress(u64 earned = 0) {
    std::scoped_lock lock(progress_mutex);
    const auto update = UpdateProgress(earned);
    if (retry_progress && !stopping) {
        if (!retry_thread.joinable()) {
            try {
                retry_thread = std::jthread(RetryProgress);
            } catch (const std::system_error& error) {
                Gow3::Log(std::string("Cannot start trophy save retries: ") + error.what());
            }
        }
        progress_changed.notify_one();
    }
    return update;
}

s32 Check(s32 context, s32 handle) {
    if (context != kContext) return kInvalidContext;
    return handle == kHandle ? 0 : kInvalidHandle;
}

// The EBOOT owns one context and handle for its trophy worker.
s32 PS4_SYSV_ABI CreateContext(s32* context, s32, u32 service_label, u64 options) {
    if (!context || service_label || options) return kInvalidArgument;
    *context = kContext;
    return 0;
}
s32 PS4_SYSV_ABI CreateHandle(s32* handle) {
    if (!handle) return kInvalidArgument;
    *handle = kHandle;
    return 0;
}
s32 PS4_SYSV_ABI RegisterContext(s32 context, s32 handle, u64 options) {
    return options ? kInvalidArgument : Check(context, handle);
}
s32 PS4_SYSV_ABI DestroyContext(s32 context) { return context == kContext ? 0 : kInvalidContext; }
s32 PS4_SYSV_ABI ReleaseHandle(s32 handle) { return handle == kHandle ? 0 : kInvalidHandle; }

s32 PS4_SYSV_ABI GetUnlockState(s32 context, s32 handle, std::array<u32, 4>* flags, u32* count) {
    if (const auto error = Check(context, handle)) return error;
    if (!flags || !count) return kInvalidArgument;
    const auto update = RefreshProgress();
    ShowToasts(update.toasts);
    if (!update.bits) return kBrokenData;
    const u64 bits = *update.bits;
    *flags = {u32(bits), u32(bits >> 32), 0, 0};
    *count = Count;
    return 0;
}

s32 PS4_SYSV_ABI Unlock(s32 context, s32 handle, s32 id, s32* platinum_id) {
    if (const auto error = Check(context, handle)) return error;
    if (!platinum_id) return kInvalidArgument;
    *platinum_id = -1;
    if (id < 0 || id >= Count) return kInvalidTrophy;
    if (id == PlatinumId) return kPlatinumCannotUnlock;
    // The EBOOT consumes each event once. Accept it even when persistence must be retried.
    const auto update = RefreshProgress(u64{1} << id);
    if (update.platinum) *platinum_id = PlatinumId;
    ShowToasts(update.toasts);
    return update.duplicate ? kAlreadyUnlocked : 0;
}
}

std::optional<u64> Gow3::Trophies::UnlockedMask() {
    const u64 bits = published_progress.load(std::memory_order_relaxed);
    return bits == kUnavailable ? std::nullopt : std::optional{bits};
}

void Gow3::Trophies::FlushProgressOnExit() {
    std::jthread worker;
    {
        std::scoped_lock lock(progress_mutex);
        stopping = true;
        worker = std::move(retry_thread);
    }
    if (worker.joinable()) {
        worker.request_stop();
        worker.join();
    }
    std::scoped_lock lock(progress_mutex);
    if (retry_progress) UpdateProgress();
    if (pending_progress) Gow3::Log("Trophy progress could not be saved before exit");
}

namespace Libraries::NpTrophy {
void RegisterLib(Core::Loader::SymbolsResolver* sym) {
    LIB_FUNCTION("XbkjbobZlCY", "libSceNpTrophy", 1, "libSceNpTrophy", CreateContext);
    LIB_FUNCTION("q7U6tEAQf7c", "libSceNpTrophy", 1, "libSceNpTrophy", CreateHandle);
    LIB_FUNCTION("TJCAxto9SEU", "libSceNpTrophy", 1, "libSceNpTrophy", RegisterContext);
    LIB_FUNCTION("LHuSmO3SLd8", "libSceNpTrophy", 1, "libSceNpTrophy", GetUnlockState);
    LIB_FUNCTION("28xmRUFao68", "libSceNpTrophy", 1, "libSceNpTrophy", Unlock);
    LIB_FUNCTION("E1Wrwd07Lr8", "libSceNpTrophy", 1, "libSceNpTrophy", DestroyContext);
    LIB_FUNCTION("GNcF4oidY0Y", "libSceNpTrophy", 1, "libSceNpTrophy", ReleaseHandle);
    LIB_FUNCTION("aTnHs7W-9Uk", "libSceNpTrophy", 1, "libSceNpTrophy", ReleaseHandle);
}
}
