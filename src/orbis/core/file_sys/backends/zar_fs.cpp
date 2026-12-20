// SPDX-License-Identifier: GPL-2.0-or-later
#include "orbis/core/file_sys/backends/zar_fs.h"
#include "main/zar.h"
#include <algorithm>
#include <cstring>
#include <limits>
#include <zarchive/zarchivereader.h>

namespace Core::FileSys {
namespace {
namespace fs = std::filesystem;
using Reader = std::shared_ptr<ZArchiveReader>;

class ZarFile final : public IFile {
public:
    ZarFile(Reader reader, ZArchiveNodeHandle node)
        : reader(std::move(reader)), node(node), length(this->reader->GetFileSize(node)) {}

    s64 Read(void* dst, u64 size) override {
        if (!size || position >= length) return 0;
        const auto count = reader->ReadFromFile(node, position, size, dst);
        if (!count) return -1;
        position += count;
        return static_cast<s64>(count);
    }
    s64 Write(const void*, u64) override { return -1; }
    bool Seek(s64 offset, Common::FS::SeekOrigin origin) override {
        using enum Common::FS::SeekOrigin;
        const auto from = origin == SetOrigin ? 0 : origin == CurrentPosition ? position : length;
        if (offset < -s64(from) || offset > std::numeric_limits<s64>::max() - s64(from)) return false;
        position = s64(from) + offset;
        return true;
    }
    u64 Tell() const override { return position; }
    u64 Size() const override { return length; }
    bool Flush() override { return true; }
    bool IsOpen() const override { return true; }
    MmapPolicy GetMmapPolicy() const override { return MmapPolicy::Copy; }
    bool Map(u8* addr, u64 size, u64 offset, u32 prot, const FileMapContext& ctx) override {
        ctx.map_anonymous(addr, size);
        const auto bytes = offset < length ? std::min(size, length - offset) : 0;
        const auto got = bytes ? reader->ReadFromFile(node, offset, bytes, addr) : 0;
        if (got < size) std::memset(addr + got, 0, size - got);
        ctx.protect(addr, size, prot);
        return got == bytes;
    }

private:
    Reader reader;
    ZArchiveNodeHandle node;
    u64 length, position{};
};

class ZarDirectory final : public IDirectory {
public:
    ZarDirectory(Reader reader, ZArchiveNodeHandle node)
        : reader(std::move(reader)), node(node) {}
    bool Next(DirEntry& out) override {
        ZArchiveReader::DirEntry item{};
        if (!reader->GetDirEntry(node, index, item)) return false;
        ++index;
        out = {std::string(item.name), item.isDirectory, item.size};
        return true;
    }
    void Rewind() override { index = 0; }

private:
    Reader reader;
    ZArchiveNodeHandle node;
    u32 index{};
};

std::unique_ptr<IFile> OpenEntry(Reader reader, std::string_view relative) {
    if (!reader) return {};
    const auto node = reader->LookUp(relative);
    if (!reader->IsFile(node)) return {};
    return std::make_unique<ZarFile>(std::move(reader), node);
}

class ZarBackend final : public IBackend {
public:
    explicit ZarBackend(fs::path root) : root(std::move(root)) {}
    bool Exists(std::string_view path) override {
        auto reader = Gow3::Zar::Reader(root);
        return reader && reader->LookUp(path) != ZARCHIVE_INVALID_NODE;
    }
    bool IsDirectory(std::string_view path) override {
        auto reader = Gow3::Zar::Reader(root);
        return reader && reader->IsDirectory(reader->LookUp(path));
    }
    std::unique_ptr<IFile> Open(std::string_view path, Common::FS::FileAccessMode mode) override {
        if (mode != Common::FS::FileAccessMode::Read) return {};
        return OpenEntry(Gow3::Zar::Reader(root), path);
    }
    std::unique_ptr<IDirectory> OpenDir(std::string_view path) override {
        auto reader = Gow3::Zar::Reader(root);
        if (!reader) return {};
        const auto node = reader->LookUp(path);
        if (!reader->IsDirectory(node)) return {};
        return std::make_unique<ZarDirectory>(std::move(reader), node);
    }
    bool IsReadOnly() const override { return true; }
    fs::path RootPath() const override { return root; }
    std::optional<std::vector<u8>> ReadFile(std::string_view path) const override {
        auto file = OpenEntry(Gow3::Zar::Reader(root), path);
        if (!file) return std::nullopt;
        std::vector<u8> data(file->Size());
        if (file->Read(data.data(), data.size()) != s64(data.size())) return std::nullopt;
        return data;
    }

private:
    fs::path root;
};
} // namespace

std::unique_ptr<IFile> OpenZarFile(const fs::path& path) {
    if (!Gow3::Zar::Active()) return {};
    const auto root = Gow3::Zar::Archive().parent_path();
    const auto relative = path.lexically_relative(root);
    if (relative.empty() || *relative.begin() == "..") return {};
    const auto text = relative.generic_u8string();
    return OpenEntry(Gow3::Zar::Reader(root), {reinterpret_cast<const char*>(text.data()), text.size()});
}

std::unique_ptr<IBackend> OpenZarBackend(const fs::path& root) {
    if (!Gow3::Zar::Reader(root)) return {};
    return std::make_unique<ZarBackend>(root);
}
} // namespace Core::FileSys
