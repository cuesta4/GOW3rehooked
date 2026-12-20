// SPDX-License-Identifier: GPL-2.0-or-later
#include "main/zar.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstring>
#include <fstream>
#include <limits>
#include <zarchive/zarchivereader.h>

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
    std::shared_ptr<ZArchiveReader> reader(ZArchiveReader::OpenFromFile(path));
    if (!reader || !reader->IsFile(reader->LookUp("eboot.bin")) ||
        !reader->IsDirectory(reader->LookUp("EXEC"))) return {};
    return reader;
}

} // namespace

bool Mount(const fs::path& archive) {
    try {
        auto path = fs::absolute(archive).lexically_normal();
        auto reader = OpenGame(path);
        if (!reader) return false;
        current.store(std::make_shared<Mounted>(Mounted{std::move(path), std::move(reader)}));
        return true;
    } catch (const std::exception&) {
        return false;
    }
}

bool Unmount() {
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
