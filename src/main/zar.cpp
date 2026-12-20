// SPDX-License-Identifier: GPL-2.0-or-later
#if defined(__MINGW32__) && !defined(NTDDI_VERSION)
#define NTDDI_VERSION 0x0A000002 // FileRenameInfoEx
#endif
#include "main/zar.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <fstream>
#include <limits>
#include <mutex>
#include <zarchive/zarchivereader.h>
#ifdef _WIN32
#include <windows.h>
#endif

namespace Gow3::Zar {
bool HasExtension(const std::filesystem::path& path) {
    const auto ext = path.extension().native();
    return ext.size() == 4 && ext[0] == '.' && (ext[1] == 'z' || ext[1] == 'Z') &&
           (ext[2] == 'a' || ext[2] == 'A') && (ext[3] == 'r' || ext[3] == 'R');
}

namespace {
namespace fs = std::filesystem;

struct Mounted {
    fs::path archive;
    std::shared_ptr<ZArchiveReader> reader;
};
std::atomic<std::shared_ptr<const Mounted>> current;
std::mutex mount_mutex;

#ifdef _WIN32
// The default MSVC ifstream does not share deletion. Allow atomic replacement
// while existing reads continue on the old file object until their last close.
class ArchiveBuffer final : public std::streambuf {
public:
    explicit ArchiveBuffer(const fs::path& path)
        : file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr)) {}
    ~ArchiveBuffer() override {
        if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    }
    bool Valid() const { return file != INVALID_HANDLE_VALUE; }

private:
    HANDLE file;
    pos_type seekoff(off_type offset, std::ios::seekdir dir, std::ios::openmode) override {
        LARGE_INTEGER distance{}, position{};
        distance.QuadPart = offset;
        const DWORD origin = dir == std::ios::beg ? FILE_BEGIN :
                             dir == std::ios::end ? FILE_END : FILE_CURRENT;
        return SetFilePointerEx(file, distance, &position, origin) ?
            pos_type(position.QuadPart) : pos_type(-1);
    }
    std::streamsize xsgetn(char* dst, std::streamsize size) override {
        DWORD got{};
        return size > 0 && size <= MAXDWORD && ReadFile(file, dst, DWORD(size), &got, nullptr) ? got : 0;
    }
};

class ArchiveStream final : public std::istream {
public:
    explicit ArchiveStream(const fs::path& path) : std::istream(nullptr), buffer(path) {
        if (buffer.Valid()) rdbuf(&buffer);
    }
private:
    ArchiveBuffer buffer;
};
#endif

class EntryBuffer final : public std::streambuf {
public:
    EntryBuffer(std::shared_ptr<ZArchiveReader> source, ZArchiveNodeHandle node)
        : reader(std::move(source)), file(node), length(reader->GetFileSize(file)) {
        setg(cache.data(), cache.data(), cache.data());
    }

private:
    std::shared_ptr<ZArchiveReader> reader;
    ZArchiveNodeHandle file;
    std::uint64_t length, next{};
    std::array<char, 8192> cache;

    pos_type seekoff(off_type offset, std::ios::seekdir dir, std::ios::openmode mode) override {
        if (!(mode & std::ios::in)) return pos_type(-1);
        const auto position = next - (egptr() - gptr());
        if (dir == std::ios::cur && offset == 0) return pos_type(position);
        const auto from = dir == std::ios::beg ? 0 : dir == std::ios::end ? length : position;
        if (offset < -off_type(from) || offset > std::numeric_limits<off_type>::max() - off_type(from))
            return pos_type(-1);
        next = off_type(from) + offset;
        setg(cache.data(), cache.data(), cache.data());
        return pos_type(next);
    }
    pos_type seekpos(pos_type pos, std::ios::openmode mode) override {
        return seekoff(off_type(pos), std::ios::beg, mode);
    }
    int_type underflow() override {
        if (gptr() != egptr()) return traits_type::to_int_type(*gptr());
        if (next >= length) return traits_type::eof();
        const auto got = reader->ReadFromFile(file, next, cache.size(), cache.data());
        if (!got) throw std::ios_base::failure("ZAR block read failed");
        next += got;
        setg(cache.data(), cache.data(), cache.data() + got);
        return traits_type::to_int_type(*gptr());
    }
    std::streamsize xsgetn(char* out, std::streamsize n) override {
        if (n <= 0) return 0;
        const auto buffered = std::min<std::streamsize>(n, egptr() - gptr());
        std::memcpy(out, gptr(), buffered);
        gbump(int(buffered));
        if (buffered == n || next >= length) return buffered;
        const auto got = reader->ReadFromFile(file, next, n - buffered, out + buffered);
        if (!got) throw std::ios_base::failure("ZAR block read failed");
        next += got;
        return buffered + got;
    }
};

class EntryStream final : public std::istream {
public:
    EntryStream(std::shared_ptr<ZArchiveReader> reader, ZArchiveNodeHandle file)
        : std::istream(nullptr), buffer(std::move(reader), file) {
        rdbuf(&buffer);
    }
private:
    EntryBuffer buffer;
};

struct Entry {
    std::shared_ptr<ZArchiveReader> reader;
    ZArchiveNodeHandle node{};
};

Entry Locate(const fs::path& path) {
    const auto mounted = current.load();
    if (!mounted || !path.is_absolute() || path == mounted->archive) return {};
    auto relative = path.lexically_normal().lexically_relative(mounted->archive.parent_path());
    if (relative.empty() || *relative.begin() == ".." || *relative.begin() == "_rehooked_" ||
        *relative.begin() == "mods") return {};
    if (relative == ".") relative.clear();
    const auto u8 = relative.generic_u8string();
    return {mounted->reader, mounted->reader->LookUp({reinterpret_cast<const char*>(u8.data()), u8.size()})};
}

std::shared_ptr<ZArchiveReader> OpenGame(const fs::path& path) {
#ifdef _WIN32
    auto file = std::make_unique<ArchiveStream>(path);
    if (!*file) return {};
    std::shared_ptr<ZArchiveReader> reader(ZArchiveReader::OpenFromStream(std::move(file)));
#else
    std::shared_ptr<ZArchiveReader> reader(ZArchiveReader::OpenFromFile(path));
#endif
    if (!reader || !reader->IsFile(reader->LookUp("eboot.bin")) ||
        !reader->IsDirectory(reader->LookUp("EXEC"))) return {};
    return reader;
}

bool RenameArchive(const fs::path& staged, const fs::path& target) {
#ifdef _WIN32
    // MoveFileEx cannot replace an open destination, even with FILE_SHARE_DELETE.
    // POSIX rename keeps the old game image alive for existing guest handles.
    const auto bytes = target.native().size() * sizeof(wchar_t);
    if (bytes > MAXDWORD - sizeof(FILE_RENAME_INFO)) return false;
    std::vector<std::byte> storage(sizeof(FILE_RENAME_INFO) + bytes);
    auto* info = reinterpret_cast<FILE_RENAME_INFO*>(storage.data());
    info->Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
    info->FileNameLength = DWORD(bytes);
    std::memcpy(info->FileName, target.c_str(), bytes);
    const HANDLE handle = CreateFileW(staged.c_str(), DELETE, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                      nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (handle == INVALID_HANDLE_VALUE) return false;
    const bool replaced = SetFileInformationByHandle(handle, FileRenameInfoEx, info, DWORD(storage.size()));
    CloseHandle(handle);
    return replaced;
#else
    std::error_code ec;
    fs::rename(staged, target, ec);
    return !ec;
#endif
}
} // namespace

bool Mount(const fs::path& archive) {
    try {
        const std::lock_guard lock(mount_mutex);
        auto path = fs::absolute(archive).lexically_normal();
        auto reader = OpenGame(path);
        if (!reader) return false;
        current.store(std::make_shared<Mounted>(Mounted{std::move(path), std::move(reader)}));
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

bool Replace(const fs::path& staged, const fs::path& target,
             const std::function<bool(ZArchiveReader&)>& verify) {
    if (!target.is_absolute() || staged.parent_path() != target.parent_path() || staged == target)
        return false;
    auto reader = OpenGame(staged);
    if (!reader) return false;
    std::shared_ptr<const Mounted> next = std::make_shared<Mounted>(Mounted{target, std::move(reader)});

    const std::lock_guard lock(mount_mutex);
    const auto mounted = current.load();
    if (!mounted || mounted->archive != target) return false;
    if (verify && !verify(*next->reader)) return false;
    if (!RenameArchive(staged, target)) return false;
    current.store(std::move(next));
    return true;
}

bool Unmount() {
    const std::lock_guard lock(mount_mutex);
    current.store(nullptr);
    return true;
}

bool Active() { return bool(current.load()); }

fs::path Archive() {
    const auto mounted = current.load();
    return mounted ? mounted->archive : fs::path{};
}

std::shared_ptr<ZArchiveReader> Reader(const fs::path& root) {
    const auto mounted = current.load();
    if (mounted && (root == mounted->archive.parent_path() || root == mounted->archive))
        return mounted->reader;
    return {};
}

std::unique_ptr<std::istream> Open(const fs::path& path) {
    auto [reader, node] = Locate(path);
    if (!reader) return std::make_unique<std::ifstream>(path, std::ios::binary);
    if (!reader->IsFile(node)) return std::make_unique<std::istream>(nullptr);
    return std::make_unique<EntryStream>(std::move(reader), node);
}

bool Exists(const fs::path& path) {
    const auto [reader, node] = Locate(path);
    std::error_code ec;
    return reader ? node != ZARCHIVE_INVALID_NODE : fs::exists(path, ec);
}

std::uintmax_t Size(const fs::path& path) {
    const auto [reader, node] = Locate(path);
    std::error_code ec;
    return reader ? reader->GetFileSize(node) : fs::file_size(path, ec);
}

std::vector<fs::path> List(const fs::path& path) {
    const auto [reader, node] = Locate(path);
    std::vector<fs::path> paths;
    if (!reader) {
        std::error_code ec;
        for (fs::directory_iterator it(path, ec), end; !ec && it != end; it.increment(ec))
            paths.push_back(it->path());
    } else if (reader->IsDirectory(node)) {
        const auto count = reader->GetDirEntryCount(node);
        for (std::uint32_t i = 0; i < count; ++i) {
            ZArchiveReader::DirEntry item;
            if (!reader->GetDirEntry(node, i, item)) break;
            const auto name = item.name;
            if (name == "." || name == ".." || name.find_first_of("/\\:") != name.npos) continue;
            paths.push_back(path / std::u8string(name.begin(), name.end()));
        }
    }
    return paths;
}
} // namespace Gow3::Zar
