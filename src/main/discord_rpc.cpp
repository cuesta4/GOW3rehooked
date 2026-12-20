// SPDX-License-Identifier: GPL-2.0-or-later
#include "main/discord_rpc.h"
#include "main/host.h"
#include "ui/game_language.h"
#include "ui/translation.h"
#include <algorithm>
#include <atomic>
#include <array>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <cstring>
#include <format>
#include <stdexcept>
#ifndef _WIN32
#include <cerrno>
#include <sys/socket.h>
#include <sys/un.h>
#endif

namespace Gow3::Discord {
namespace {
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

constexpr auto clear_timeout = 350ms;
constexpr auto shutdown_timeout = 500ms;
constexpr std::string_view app_id = "1571489117047496735";

struct Scene {
    std::string_view name;
    unsigned message{}, point{}, exact{};
};
std::mutex scene_mutex;
Scene scene{"Starting game"};

// A save can finish loading before the first area opens, or after a return to
// the title screen. Keep scene, read tickets and metadata in the same epoch.
// Discord IPC expects Unix seconds. Keep both anchors across IPC reconnects.
std::int64_t UnixSeconds() {
    using namespace std::chrono;
    return duration_cast<seconds>(system_clock::now().time_since_epoch()).count();
}
const std::int64_t session_start = UnixSeconds();

struct Metadata {
    std::int64_t save_start{};
    std::string difficulty;

    std::int64_t Start(bool total) const {
        return total && save_start > 0 ? save_start : session_start;
    }
};
Metadata save;
std::uint64_t session_id = 1;
unsigned payloads{};
struct Snapshot { Scene area; Metadata metadata; };

Scene ResolveScene() {
    if (scene.exact == 29) return {"Upper Labyrinth Bridge", 629, 29};
    if (scene.exact == 17 || scene.exact == 18) return {"Upper Chamber of the Flame", 617, scene.exact};
    return scene;
}

Snapshot CurrentScene() {
    std::scoped_lock guard(scene_mutex);
    const auto area = ResolveScene();
    return {area, area.message ? save : Metadata{}};
}

// File I/O belongs to the RPC worker, never the guest save or render thread.
std::vector<unsigned char> ReadCatalog(UI::GameLanguage lang) {
    const auto file = std::format("R_LANG_{}.WAD", UI::LanguageWadCode(lang));
    try {
        return ReadFile(PortDirectory().parent_path() / "EXEC/WAD/PS4_LE" / file);
    } catch (const std::runtime_error&) {
        return {};
    }
}

std::string_view CatalogPrefix(const std::vector<unsigned char>& bytes, size_t limit) {
    if (bytes.empty()) return {};
    return {reinterpret_cast<const char*>(bytes.data()), std::min(bytes.size(), limit)};
}

// Reject markup and characters that cannot be embedded directly in the JSON payload.
std::string CatalogText(std::string_view data, unsigned message, size_t min_size, size_t max_size) {
    const auto key = std::format("*{}*\r\n", message);
    const auto pos = data.find(key);
    if (pos == data.npos) return {};
    const auto start = pos + key.size();
    const auto end = data.find_first_of("\r\n", start);
    if (end == data.npos || end - start < min_size || end - start > max_size) return {};
    const auto value = data.substr(start, end - start);
    for (unsigned char c : value)
        if (c < 32 || c == '"' || c == '\\' || c == '[') return {};
    return std::string(value);
}

std::string Localized(const Scene& location, UI::GameLanguage lang) {
    if (!location.message) return UI::Tr(lang, location.name == "Main Menu" ? "Main Menu" : "Starting");
    const auto bytes = ReadCatalog(lang);
    auto title = CatalogText(CatalogPrefix(bytes, 512 * 1024), location.message, 2, 128);
    if (title.empty()) title = location.name;
    return title;
}

// Resolve only the four authored difficulty strings. Never publish arbitrary save text.
using Levels = std::array<std::string, 4>;
const Levels& LevelNames(UI::GameLanguage lang) {
    static const auto names = [] {
        std::array<Levels, size_t(UI::GameLanguage::Count)> result{};
        for (size_t i = 0; i < result.size(); ++i) {
            const auto bytes = ReadCatalog(UI::GameLanguage(i));
            const auto data = CatalogPrefix(bytes, 8192);
            for (unsigned j = 0; j < result[i].size(); ++j)
                result[i][j] = CatalogText(data, j + 3, 1, 64);
        }
        return result;
    }();
    return names.at(size_t(lang));
}

int LevelIndex(std::string_view name) {
    if (!name.empty()) {
        for (size_t i = 0; i < size_t(UI::GameLanguage::Count); ++i) {
            const auto& levels = LevelNames(UI::GameLanguage(i));
            for (int j = 0; j < 4; ++j) if (levels[j] == name) return j;
        }
    }
    return -1;
}

std::atomic<bool> show_image{false}, show_time{true}, show_difficulty{false};

unsigned MountBit(std::string_view mount) {
    if (!mount.starts_with("/savedata")) return 0;
    mount.remove_prefix(9);
    unsigned index{};
    const auto end = mount.data()+mount.size();
    const auto parsed = std::from_chars(mount.data(), end, index);
    return parsed.ec == std::errc{} && parsed.ptr == end && index < 16 ? 1u << index : 0;
}

// Only public application asset keys go to Discord.
std::string Assets(unsigned point) {
    if (!point || point > 30) return R"({"large_image":"icon0"})";
    return std::format(R"({{"large_image":"savept{:02}","small_image":"icon0"}})", point);
}

// A stop request interrupts polling and reconnect delays. Display preferences
// are sampled at the next poll.
void Wait(std::stop_token stop, std::chrono::milliseconds duration) {
    thread_local std::condition_variable_any wake;
    thread_local std::mutex mutex;
    std::unique_lock lock(mutex);
    wake.wait_for(lock, stop, duration, [] { return false; });
}

// Keep the location message and representative SAVEPT artwork together.
// Scene families come from EXEC/DEV/LOCALWADS.DCS. An area can span several
// WADs, so the picture between save points is an estimate.
constexpr Scene Location(std::string_view code) {
    if (code.size() != 6 || code.find_first_not_of("0123456789", 3) != code.npos) return {};
    const auto group = code.substr(0, 3);
    const auto n = code.substr(3);
    if (group == "POS") return {"Mount Olympus", 801, n >= "800" ? 25u : 1u};
    if (group == "HDS") {
        if (n == "025") return {"River Styx", 802, 2};
        if (n >= "200" && n < "300") return {"The Depths of Hades", 626, 26};
        if (n == "350" || n == "375") return {"Judges of the Underworld", 804, 3};
        if (n >= "500" && n <= "530") return {"The Forge", 805, 4};
        if (n >= "675" && n <= "690") return {"Hades' Throne Room", 630, 30};
        if (n >= "600" && n < "675") return {"Palace of Hades", 806, 5};
        return {"Realm of Hades", 803, 2};
    }
    if (group == "ICA" || (group == "BAS" && n >= "800")) return {"The Chain of Balance", 809, 8};
    if (group == "BAS" && n < "500") return {"The City of Olympia", 807, 6};
    if (group == "BAS") return {"The Path of Eos", 808, 7};
    if (group == "CAV") {
        if (n < "300") return {"Caverns' Hidden Passageway", 623, 23};
        if (n >= "600") return {"Daedalus' Prison", 619, 19};
        return {"The Caverns", 810, 12};
    }
    if (group == "OLY") {
        if (n == "125" || n == "400") return {"The Forum", 820, 22};
        if (n <= "160") return {"The Flame of Olympus", 811, n <= "115" ? 9u : 17u};
        if (n <= "375") return {"The Olympian Citadel", 812, 28};
        if (n == "500") return {"Poseidon's Chamber", 813, 27};
        if (n == "600") return {"The Upper Gardens", 814, 11};
        if (n == "700") return {"Aphrodite's Chamber", 815, 10};
        if (n == "800") return {"The Archives", 816, 16};
        if (n == "905") return {"Caverns' Hidden Passageway", 623, 23};
        if (n >= "900") return {"Hera's Garden", 817, 11};
        return {"Olympus", 11373, 28};
    }
    if (group == "CRN" && n < "100") return {"Pit of Tartarus", 624, 24};
    if (group == "CRN") return {"Tartarus", 818, 20};
    if (group == "LAB") {
        if (n < "300") return {"The Labyrinth", 822, 13};
        if (n < "310") return {"Heart of the Labyrinth", 614, 14};
        if (n < "400") return {"Upper Labyrinth Bridge", 629, 29};
        if (n < "500") return {"Destroyed Chambers", 616, 16};
        return {"Top of the Labyrinth", 615, 15};
    }
    if (group == "GAZ") return {"Zeus", 839, n < "200" ? 18u : 21u};
    return {};
}

constexpr Scene Identify(std::string_view path) {
    if (path.starts_with("/app0/")) path.remove_prefix(5);
    else if (path.starts_with("/hostapp/")) path.remove_prefix(8);
    else return {};
    constexpr std::string_view music = "/EXEC/SOUNDS/STREAMS_PS4/MUSIC/";
    if (path.starts_with(music) && path.ends_with(".XVAG")) {
        path.remove_prefix(music.size());
        if (path == "MENU_LOOP.XVAG") return {"Main Menu"};
        if (path.starts_with("ARENA")) return {"Combat Arena", 8019};
        return Location(path.substr(0, 6));
    }
    constexpr std::string_view root = "/EXEC/WAD/PS4_LE/";
    if (!path.starts_with(root) || !path.ends_with(".WAD")) return {};
    path.remove_prefix(root.size());
    path.remove_suffix(4);
    if (path == "SHELL") return {"Main Menu"};
    if (path == "FREE0") return {"Combat Arena", 8019};
    if (path.starts_with("CHALLENGE")) return {"Challenges", 8018};
    if (path == "ENDOFGAME") return {"End of Game", 20611};
    if (path == "HERMES" || path == "HERMES10") return {"The Olympian Citadel", 812, 28};
    return Location(path);
}

static_assert(Identify("/app0/EXEC/WAD/PS4_LE/BAS800.WAD").point == 8 && Location("BAS800").message == 809);
static_assert(Identify("/hostapp/EXEC/SOUNDS/STREAMS_PS4/MUSIC/MENU_LOOP.XVAG").name == "Main Menu");
static_assert(Identify("/app0/EXEC/SOUNDS/STREAMS_PS4/MUSIC/OLY12501I.XVAG").point == 22 && Location("OLY125").message == 820);
static_assert(Identify("/app0/EXEC/WAD/PS4_LE/HDS675AI1HADES.WAD").name.empty());
static_assert(Identify("/app0/EXEC/WAD/PS4_LE/R_LANG_EN.WAD").name.empty());
static_assert(Identify("/savedata0/EXEC/WAD/PS4_LE/HDS500.WAD").name.empty());

// Discord IPC v1, little-endian on both supported x86-64 targets. Nonblocking I/O keeps
// shutdown bounded even when the client stops reading or leaves a frame incomplete.
enum Opcode : uint32_t { Handshake, Frame, Close, Ping, Pong };
struct Header { uint32_t opcode, length; };
static_assert(sizeof(Header) == 8);
struct Connection {
#ifdef _WIN32
    HANDLE pipe = INVALID_HANDLE_VALUE;
    ~Connection() { if (pipe != INVALID_HANDLE_VALUE) CloseHandle(pipe); }

    bool Open() {
        for (int i = 0; i < 10; ++i) {
            const auto name = std::format(R"(\\.\pipe\discord-ipc-{})", i);
            pipe = CreateFileA(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                               SECURITY_SQOS_PRESENT | SECURITY_IDENTIFICATION, nullptr);
            if (pipe != INVALID_HANDLE_VALUE) {
                DWORD mode = PIPE_READMODE_BYTE | PIPE_NOWAIT;
                return SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);
            }
        }
        return false;
    }

    int Read(char* out, size_t size) {
        DWORD n{};
        if (::ReadFile(pipe, out, DWORD(size), &n, nullptr)) return int(n);
        return GetLastError() == ERROR_NO_DATA ? 0 : -1;
    }

    bool Write(const std::string& bytes) {
        DWORD n{};
        return WriteFile(pipe, bytes.data(), DWORD(bytes.size()), &n, nullptr) && n == bytes.size();
    }
#else
    int fd = -1;
    ~Connection() { if (fd >= 0) close(fd); }

    bool Open() {
        const char* dir = std::getenv("XDG_RUNTIME_DIR");
        if (!dir || !*dir) dir = std::getenv("TMPDIR");
        if (!dir || !*dir) dir = "/tmp";
        for (const char* sub : {"", "app/com.discordapp.Discord/", "snap.discord/"}) {
            for (int i = 0; i < 10; ++i) {
                sockaddr_un address{};
                address.sun_family = AF_UNIX;
                const auto name = std::format("{}/{}discord-ipc-{}", dir, sub, i);
                if (name.size() >= sizeof(address.sun_path)) continue;
                std::memcpy(address.sun_path, name.c_str(), name.size() + 1);
                fd = socket(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
                if (fd < 0) return false;
                if (!connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address))) return true;
                close(fd);
                fd = -1;
            }
        }
        return false;
    }

    int Read(char* out, size_t size) {
        const auto n = recv(fd, out, size, 0);
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return 0;
        return n > 0 ? int(n) : -1;
    }

    bool Write(const std::string& bytes) {
        return send(fd, bytes.data(), bytes.size(), MSG_NOSIGNAL) == ssize_t(bytes.size());
    }
#endif
    bool Send(Opcode op, std::string_view body) {
        const Header header{op, uint32_t(body.size())};
        std::string packet(reinterpret_cast<const char*>(&header), sizeof(header));
        packet.append(body);
        return Write(packet);
    }
};

bool JsonValueIs(std::string_view body, std::string_view field, std::string_view value) {
    const auto key = body.find(field);
    if (key == body.npos) return false;
    const auto colon = body.find(':', key + field.size());
    if (colon == body.npos) return false;
    const auto start = body.find_first_not_of(" \r\n\t", colon + 1);
    return start != body.npos && body.substr(start).starts_with(value);
}

template<class Ipc, class OnFrame>
bool ReadFrames(Ipc& ipc, std::string& pending, OnFrame on_frame) {
    char chunk[4096];
    const int n = ipc.Read(chunk, sizeof(chunk));
    if (n < 0) return false;
    pending.append(chunk, size_t(n));
    while (pending.size() >= sizeof(Header)) {
        Header header;
        std::memcpy(&header, pending.data(), sizeof(header));
        if (header.length > 64 * 1024 || header.opcode == Close) return false;
        if (pending.size() < sizeof(header) + header.length) break;
        const std::string_view body(pending.data() + sizeof(header), header.length);
        if (header.opcode == Ping && !ipc.Send(Pong, body)) return false;
        if (header.opcode == Frame && !on_frame(body)) return false;
        pending.erase(0, sizeof(header) + header.length);
    }
    return true;
}

template<class Ipc>
void ClearActivity(Ipc& ipc, std::string& pending, unsigned pid, Clock::time_point deadline) {
    if (!ipc.Send(Frame, std::format(
        R"({{"cmd":"SET_ACTIVITY","args":{{"pid":{},"activity":null}},"nonce":"clear"}})", pid))) return;
    while (Clock::now() < deadline) {
        if (!ReadFrames(ipc, pending, [](std::string_view body) {
            // The matching response ends the attempt even if Discord rejected it.
            return !JsonValueIs(body, R"("cmd")", R"("SET_ACTIVITY")") ||
                   !JsonValueIs(body, R"("nonce")", R"("clear")");
        })) return;
        std::this_thread::sleep_until(std::min(deadline, Clock::now() + 10ms));
    }
}

std::string Activity(unsigned pid, unsigned nonce, std::string_view details, UI::GameLanguage lang,
                     unsigned point, std::int64_t start, int level) {
    std::string state;
    if (level >= 0) {
        const auto& name = LevelNames(lang)[level];
        if (!name.empty()) state = std::format("{} · {}", UI::Tr(lang, "Difficulty"), name);
    }
    if (!state.empty()) state = std::format(R"(,"state":"{}")", state);
    return std::format(
        R"({{"cmd":"SET_ACTIVITY","args":{{"pid":{},"activity":{{"type":0,)"
        R"("name":"God of War III Remastered","details":"{}"{},"timestamps":{{"start":{}}},"assets":{}}}}},"nonce":"{}"}})",
        pid, details, state, start, Assets(point), nonce);
}

void Session(std::stop_token stop) {
    Connection ipc;
    if (!ipc.Open() || !ipc.Send(Handshake, std::format(R"({{"v":1,"client_id":"{}"}})", app_id))) return;
#ifdef _WIN32
    const auto pid = GetCurrentProcessId();
#else
    const auto pid = getpid();
#endif
    const auto deadline = Clock::now() + 10s;
    auto next = Clock::now();
    bool ready = false;
    std::string pending;
    auto changed = Clock::now();
    std::string_view candidate, last;
    auto language = UI::GameLanguage::Count, published = language;
    unsigned nonce = 0;
    std::int64_t published_start = 0;
    int published_level = -1;
    unsigned published_point = 0, candidate_point = 0;
    while (!stop.stop_requested()) {
        if (!ReadFrames(ipc, pending, [&](std::string_view body) {
            if (JsonValueIs(body, R"("evt")", R"("ERROR")")) {
                Log("Discord rejected Rich Presence. Check the application ID.");
                return false;
            }
            if (JsonValueIs(body, R"("evt")", R"("READY")")) ready = true;
            if (DebugEnabled() && body.contains("\"SET_ACTIVITY\"") && body.contains("\"nonce\""))
                Log("Discord RPC: received SET_ACTIVITY response");
            return true;
        })) return;
        if (!ready && Clock::now() >= deadline) return;
        // One transition can open multiple scenes. Wait for the stream to settle before
        // publishing a change, and leave at least five seconds between activity updates.
        const auto [snapshot, metadata] = CurrentScene();
        const auto current = snapshot.name;
        const unsigned point = AreaImage() ? snapshot.point : 0;
        const auto lang = UI::TextLanguage();
        if (current != candidate || lang != language || point != candidate_point) {
            candidate_point = point;
            language = lang;
            candidate = current;
            changed = Clock::now();
        }
        const auto start = metadata.Start(PlayTime());
        const int level = ready && Difficulty() ? LevelIndex(metadata.difficulty) : -1;
        if (stop.stop_requested()) break;
        const bool dirty = current != last || lang != published || start != published_start ||
                           point != published_point || level != published_level;
        if (ready && dirty && Clock::now() >= next && Clock::now() - changed >= 1s) {
            const auto details = Localized(snapshot, lang);
            if (stop.stop_requested()) break;
            const auto payload = Activity(pid, ++nonce, details, lang, point, start, level);
            published_level = level;
            published_start = start;
            published_point = point;
            if (!ipc.Send(Frame, payload)) return;
            if (DebugEnabled()) Log(std::format("Discord RPC: sent {}", details));
            published = lang;
            last = current;
            next = Clock::now() + 5s;
        }
        Wait(stop, 200ms);
    }
    if (ready) ClearActivity(ipc, pending, pid, Clock::now() + clear_timeout);
}

class RpcWorker {
public:
    explicit RpcWorker(void (*session)(std::stop_token)) : session(session) {}
    ~RpcWorker() { ShutdownFor(0ms); }

    bool SetEnabled(bool value) {
        std::scoped_lock lock(mutex);
        if (closing) return !value;
        if (value && !thread.joinable()) {
            try {
                thread = std::jthread([this] { Run(); });
            } catch (const std::exception&) {
                return false;
            }
        }
        enabled = value;
        if (!enabled) stop.request_stop();
        wake.notify_all();
        return true;
    }

    bool ShutdownFor(std::chrono::milliseconds timeout) {
        const auto deadline = Clock::now() + timeout;
        std::unique_lock lock(mutex);
        closing = true;
        stop.request_stop();
        wake.notify_all();
        return wake.wait_until(lock, deadline, [&] { return exited || !thread.joinable(); });
    }

private:
    void Run() {
        std::unique_lock lock(mutex);
        for (;;) {
            wake.wait(lock, [&] { return enabled || closing; });
            if (closing) break;
            stop = std::stop_source{};
            const auto token = stop.get_token();
            lock.unlock();
            try {
                session(token);
            } catch (const std::exception&) {
                TryLog("Discord Rich Presence session failed, retrying");
            }
            if (!token.stop_requested()) Wait(token, 10s);
            lock.lock();
        }
        exited = true;
        wake.notify_all();
    }

    void (*session)(std::stop_token);
    std::mutex mutex;
    std::condition_variable wake;
    std::stop_source stop{std::nostopstate};
    bool enabled = false;
    bool closing = false;
    bool exited = false;
    std::jthread thread;
};

RpcWorker& Worker() {
    static RpcWorker worker(Session);
    return worker;
}
} // namespace

void SetDisplay(bool area_image, bool play_time, bool difficulty) {
    show_difficulty.store(difficulty);
    show_image.store(area_image);
    show_time.store(play_time);
}

bool AreaImage() { return show_image.load(); }
bool PlayTime() { return show_time.load(); }

bool Difficulty() { return show_difficulty.load(); }

namespace {
int ParseTime(std::string_view time) {
    // Only publish numeric H:MM:SS metadata, never the rest of the save description.
    int total = 0;
    for (int part = 0; part < 3; ++part) {
        const size_t colon = time.find(':');
        const auto number = time.substr(0, colon);
        int value = 0;
        if ((colon == time.npos) != (part == 2) || number.empty() || number.size() > 5 ||
            (part && number.size() != 2) || number.find_first_not_of("0123456789") != number.npos ||
            std::from_chars(number.data(), number.data() + number.size(), value).ec != std::errc{} ||
            (part && value >= 60)) {
            return -1;
        }
        total = total * 60 + value;
        if (part < 2) time.remove_prefix(colon + 1);
    }
    return total;
}
} // namespace

void SetSaveMetadata(std::uint64_t session, std::string_view time, std::string_view difficulty) {
    const int seconds = ParseTime(time);
    // Only the IPC worker resolves the label against language files, and only when requested.
    if (difficulty.size() > 64) difficulty = {};
    const Metadata data{seconds < 0 ? 0 : UnixSeconds() - seconds, std::string(difficulty)};
    std::scoped_lock guard(scene_mutex);
    if (session == session_id) save = data;
}

std::uint64_t TakeSaveAccess(std::string_view mount) {
    const auto bit = MountBit(mount);
    std::scoped_lock guard(scene_mutex);
    if (!(payloads & bit)) return 0;
    payloads &= ~bit;
    return session_id;
}

void FileOpened(std::string_view path) {
    if (path.starts_with("/savedata") && path.ends_with("/SAVEDATA")) {
        std::scoped_lock guard(scene_mutex);
        payloads |= MountBit(path.substr(0, path.size()-9));
        return;
    }
    constexpr std::string_view icons = "/EXEC/ICONS/SAVEDATA/SAVEPT";
    if (path.starts_with("/app0/") || path.starts_with("/hostapp/")) {
        const auto local = path.substr(path.starts_with("/app0/") ? 5 : 8);
        if (local.starts_with(icons) && local.size() == icons.size()+6 && local.ends_with(".PNG")) {
            const auto digits = local.substr(icons.size(), 2);
            if (digits.find_first_not_of("0123456789") != digits.npos) return;
            const unsigned point = (digits[0]-'0')*10 + digits[1]-'0';
            std::scoped_lock guard(scene_mutex);
            // Only accept known alternatives within the same scene. A save
            // browser can read unrelated PNGs while an area is still active.
            if (scene.point == 9 && (point == 9 || point == 17 || point == 18))
                scene.exact = point;
            if (scene.point == 14 && (point == 14 || point == 29))
                scene.exact = point;
            return;
        }
    }
    const auto next = Identify(path);
    if (next.name.empty()) return;
    std::scoped_lock guard(scene_mutex);
    if (next.name == "Main Menu") {
        ++session_id;
        payloads = 0;
        save = {};
    }
    if (scene.point != next.point || scene.message != next.message || scene.name != next.name) scene = next;
}

bool SetEnabled(bool enabled) {
    return Worker().SetEnabled(enabled);
}

void Shutdown() {
    // The event loop uses ExitImmediately. Keep the wait bounded even if the
    // worker is still inside a file read or a system call.
    Worker().ShutdownFor(shutdown_timeout);
}
} // namespace Gow3::Discord
