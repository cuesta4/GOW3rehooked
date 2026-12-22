// SPDX-License-Identifier: GPL-2.0-or-later
#include "main/compress.h"
#include "main/host.h"
#include <winioctl.h>
#include <algorithm>
#include <cwchar>
#include <format>
#include <stdexcept>
#include <thread>
#include <vector>

namespace fs = std::filesystem;

namespace Gow3::Compress {
namespace {
struct File {
    fs::path path;
    std::uint64_t size;
};

// The request on a read handle: it works on files other handles keep open, the running executable included.
DWORD Control(const fs::path& path, DWORD code, void* in, DWORD in_size, void* out = nullptr, DWORD out_size = 0) {
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                    OPEN_EXISTING, 0, nullptr);
    if (file == INVALID_HANDLE_VALUE) return GetLastError();
    DWORD size{};
    const DWORD error = DeviceIoControl(file, code, in, in_size, out, out_size, &size, nullptr) ? ERROR_SUCCESS : GetLastError();
    CloseHandle(file);
    return error;
}

bool Compressed(const fs::path& path) {
    std::byte info[64];
    return Control(path, FSCTL_GET_EXTERNAL_BACKING, nullptr, 0, info, sizeof(info)) == ERROR_SUCCESS;
}

DWORD Change(const fs::path& path, bool compress) {
    struct { WOF_EXTERNAL_INFO wof; FILE_PROVIDER_EXTERNAL_INFO_V1 file; } info{
        {WOF_CURRENT_VERSION, WOF_PROVIDER_FILE}, {FILE_PROVIDER_CURRENT_VERSION, FILE_PROVIDER_COMPRESSION_XPRESS16K, 0}};
    return compress ? Control(path, FSCTL_SET_EXTERNAL_BACKING, &info, sizeof(info)) : Control(path, FSCTL_DELETE_EXTERNAL_BACKING, nullptr, 0);
}

std::uint64_t SizeOnDisk(const File& file) {
    DWORD high{};
    SetLastError(ERROR_SUCCESS);
    const DWORD low = GetCompressedFileSizeW(file.path.c_str(), &high);
    return low == INVALID_FILE_SIZE && GetLastError() ? file.size : std::uint64_t(high) << 32 | low;
}

std::uint64_t SizeOnDisk(const std::vector<File>& files) {
    std::uint64_t total = 0;
    for (const File& file : files) total += SizeOnDisk(file);
    return total;
}

// Hard disks work on one file at a time: parallel files would interleave on the disk and cost seeks.
unsigned Threads(const wchar_t* volume_root) {
    wchar_t volume[64]{};
    if (!GetVolumeNameForVolumeMountPointW(volume_root, volume, DWORD(std::size(volume)))) return 1;
    volume[std::wcslen(volume) - 1] = L'\0'; // without the slash it names the device
    STORAGE_PROPERTY_QUERY query{StorageDeviceSeekPenaltyProperty, PropertyStandardQuery, {}};
    DEVICE_SEEK_PENALTY_DESCRIPTOR seek{};
    const HANDLE device = CreateFileW(volume, 0, FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING, 0, nullptr);
    if (device == INVALID_HANDLE_VALUE) return 1;
    DWORD size{};
    const bool known = DeviceIoControl(device, IOCTL_STORAGE_QUERY_PROPERTY, &query, sizeof(query), &seek, sizeof(seek), &size, nullptr);
    CloseHandle(device);
    return known && !seek.IncursSeekPenalty ? std::max(1u, std::thread::hardware_concurrency()) : 1;
}
} // namespace

Result Run(const fs::path& game, bool compress, Progress& progress) {
    wchar_t root[MAX_PATH]{}, system[16]{};
    if (!GetVolumePathNameW(game.c_str(), root, DWORD(std::size(root))) ||
        !GetVolumeInformationW(root, nullptr, 0, nullptr, nullptr, nullptr, system, DWORD(std::size(system))) || std::wcscmp(system, L"NTFS"))
        throw std::runtime_error("The game folder must be on an NTFS drive.");

    std::vector<File> files, work;
    for (fs::recursive_directory_iterator it(game, fs::directory_options::skip_permission_denied), end; it != end; ++it) {
        if (it.depth() == 0 && it->path().filename() == PortDir::Root) it.disable_recursion_pending();
        if (it->symlink_status().type() == fs::file_type::regular) files.push_back({it->path(), it->file_size()});
    }
    Result result{.before = SizeOnDisk(files)};
    std::uint64_t total = 0, grows = 0;
    for (const File& file : files) {
        if (!file.size || Compressed(file.path) == compress) continue;
        work.push_back(file);
        total += file.size;
        if (!compress) grows += file.size - std::min(file.size, SizeOnDisk(file));
    }
    ULARGE_INTEGER available{};
    if (grows && GetDiskFreeSpaceExW(game.c_str(), &available, nullptr, nullptr) && available.QuadPart < grows)
        throw std::runtime_error("There is not enough free disk space.");
    std::ranges::sort(work, std::greater{}, &File::size); // the threads end together
    progress.total = total;

    std::atomic<size_t> next{}, failed{};
    std::atomic<DWORD> fatal{};
    {
        std::vector<std::jthread> threads;
        for (size_t i = 0, count = std::min<size_t>(Threads(root), work.size()); i < count; ++i) threads.emplace_back([&] {
            SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL); // the menu keeps drawing
            for (size_t n; !progress.cancel && !fatal && (n = next++) < work.size(); progress.done += work[n].size) {
                const DWORD error = Change(work[n].path, compress);
                if (!error || error == ERROR_COMPRESSION_NOT_BENEFICIAL) continue;
                if (error == ERROR_DISK_FULL || error == ERROR_INVALID_FUNCTION || error == ERROR_NOT_SUPPORTED) fatal = error;
                const auto name = work[n].path.filename().u8string();
                Log(std::format("Game file compression: {}: error {}", std::string(name.begin(), name.end()), error));
                ++failed;
            }
        });
    }
    if (fatal) throw std::runtime_error(fatal == ERROR_DISK_FULL ? "There is not enough free disk space." : "Windows cannot compress files on this drive.");
    result.after = SizeOnDisk(files);
    result.failed = failed;
    Log(std::format("Game file compression: {}, processed {} of {} files, {} -> {} MiB, {} failed{}", compress ? "compress" : "restore",
                    std::min(next.load(), work.size()), files.size(), result.before >> 20, result.after >> 20, result.failed,
                    progress.cancel ? ", cancelled" : ""));
    return result;
}
} // namespace Gow3::Compress
