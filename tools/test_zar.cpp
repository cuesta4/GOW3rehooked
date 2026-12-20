// SPDX-License-Identifier: GPL-2.0-or-later
// Standalone ZAR regression. Optional arguments: archive and original folder
// for a read-only comparison against the WAD used by the external packer test.
#include "main/zar.h"
#include "orbis/core/file_sys/backends/zar_fs.h"
#include <zarchive/zarchivereader.h>
#include <zarchive/zarchivewriter.h>
#include <cassert>
#include <chrono>
#include <fstream>
#include <iostream>
#include <thread>

namespace fs = std::filesystem;
using namespace Gow3;

static void WriteGame(const fs::path& path, std::string_view contents) {
    std::ofstream file(path, std::ios::binary);
    ZArchiveWriter writer([](int32_t, void*) {}, [](const void* bytes, size_t count, void* ctx) {
        static_cast<std::ofstream*>(ctx)->write(static_cast<const char*>(bytes), count);
    }, &file);
    if (!writer.StartNewFile("eboot.bin")) throw std::runtime_error("eboot");
    writer.AppendData("synthetic", 9);
    if (!writer.MakeDir("EXEC") || !writer.StartNewFile("EXEC/TEST.WAD"))
        throw std::runtime_error("test file");
    writer.AppendData(contents.data(), contents.size());
    writer.Finalize();
    file.close();
    assert(file);
}

static void Compare(const fs::path& root, const std::string& expected, std::string_view relative) {
    auto stream = Zar::Open(root / relative);
    assert(stream && *stream && stream->peek() == static_cast<unsigned char>(expected.front()));
    assert(stream->tellg() == 0);
    std::string actual(expected.size(), '\0');
    stream->read(actual.data(), actual.size());
    assert(actual == expected && stream->tellg() == std::streamoff(expected.size()));
    stream->seekg(-1, std::ios::end);
    const auto last = stream->tellg();
    assert(stream->get() == static_cast<unsigned char>(expected.back()));
    stream->seekg(last);
    stream->seekg(-1, std::ios::cur);
    assert(stream->get() == static_cast<unsigned char>(expected[expected.size()-2]));
    stream->seekg(-1, std::ios::beg);
    assert(!*stream);

    using namespace Common::FS;
    auto backend = Core::FileSys::OpenZarBackend(root);
    assert(backend && backend->IsReadOnly() && backend->Exists(relative));
    assert(!backend->Open(relative, FileAccessMode::ReadWrite));
    auto file = backend->Open(relative, FileAccessMode::Read);
    assert(file && file->Size() == expected.size());
    assert(file->Seek(65530, SeekOrigin::SetOrigin));
    assert(file->Read(actual.data(), 32768) == 32768);
    assert(!expected.compare(65530, 32768, actual, 0, 32768));
    assert(!file->Seek(-100000, SeekOrigin::CurrentPosition));
    assert(file->Seek(-3, SeekOrigin::End));
    assert(file->Read(actual.data(), 6) == 3 && file->Read(actual.data(), 1) == 0);
    bool protected_page = false;
    Core::FileSys::FileMapContext map;
    map.map_anonymous = [](u8* dst, u64 size) { std::memset(dst, 1, size); };
    map.protect = [&](u8*, u64, u32) { protected_page = true; };
    std::array<u8, 4096> page{};
    assert(file->Map(page.data(), page.size(), expected.size()-17, 0, map));
    assert(protected_page && page[17] == 0 && file->Tell() == file->Size());
    assert(std::memcmp(page.data(), expected.data()+expected.size()-17, 17) == 0);
}

int main(int argc, char** argv) {
    for (auto path : {"game.zar", "game.ZAR", "game.ZaR", "game.zAr"}) assert(Zar::HasExtension(path));
    for (auto path : {"game", "game.zar.tmp", "game.zara", "game.zar/eboot.bin"}) assert(!Zar::HasExtension(path));
    const auto root = fs::temp_directory_path() /
        ("zar-test-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    if (!fs::create_directory(root)) return 1;
    const auto archive = root / "game.zar", other = root / "other.zar";
    std::string data(1'000'001, '\0');
    for (size_t i = 0; i < data.size(); ++i) data[i] = char((i * 17) ^ (i >> 9));
    WriteGame(archive, data);
    assert(Zar::Mount(archive) && Zar::Archive() == archive);
    assert(!Zar::Mount(other) && Zar::Active());
    assert(Zar::Exists(root / "EXEC") && !Zar::Exists(root / "missing"));
    assert(!*Zar::Open(root / "missing") && !*Zar::Open(root / "EXEC"));
    assert(Zar::Size(root / "exec/test.wad") == data.size());
    assert(Zar::List(root / "EXEC") == std::vector<fs::path>{root / "EXEC/TEST.WAD"});
    auto backend = Core::FileSys::OpenZarBackend(root);
    auto dir = backend->OpenDir("EXEC");
    Core::FileSys::DirEntry entry;
    assert(dir->Next(entry) && entry.name == "TEST.WAD" && !dir->Next(entry));
    dir->Rewind();
    assert(dir->Next(entry) && entry.size == data.size());
    std::jthread worker([&] { Compare(root, data, "exec/test.wad"); });
    Compare(root, data, "EXEC/TEST.WAD");
    worker.join();
    auto old = Core::FileSys::OpenZarFile(root / "EXEC/TEST.WAD");
    auto oldStream = Zar::Open(root / "EXEC/TEST.WAD");
    auto original = Zar::Reader(root);
    const auto unchanged = [&] {
        assert(Zar::Reader(root) == original && Zar::Size(root / "EXEC/TEST.WAD") == data.size());
        std::unique_ptr<ZArchiveReader> onDisk(ZArchiveReader::OpenFromFile(archive));
        assert(onDisk && onDisk->GetFileSize(onDisk->LookUp("EXEC/TEST.WAD")) == data.size());
    };
    std::ofstream(other, std::ios::binary) << "invalid archive";
    assert(!Zar::Replace(other, archive) && fs::exists(other));
    unchanged();
    WriteGame(other, "new");
    bool checked = false;
    assert(!Zar::Replace(other, archive, [&](ZArchiveReader& candidate) {
        checked = true;
        assert(candidate.GetFileSize(candidate.LookUp("EXEC/TEST.WAD")) == 3);
        return false;
    }));
    assert(checked && fs::exists(other));
    unchanged();
    assert(!Zar::Replace(other, archive, [&](ZArchiveReader&) {
        // Force the filesystem operation to fail after the staged reader opened.
        const auto removed = fs::remove(other);
        assert(removed);
        return true;
    }));
    unchanged();
    WriteGame(other, "new");
    ZArchiveReader* verified = nullptr;
    assert(Zar::Replace(other, archive, [&](ZArchiveReader& candidate) {
        verified = &candidate;
        return true;
    }));
    assert(!fs::exists(other) && Zar::Archive() == archive && Zar::Reader(root).get() == verified);
    auto replacement = Zar::Open(root / "EXEC/TEST.WAD");
    assert(replacement->get() == 'n' && Zar::Size(root / "EXEC/TEST.WAD") == 3);
    auto newGuest = backend->Open("EXEC/TEST.WAD", Common::FS::FileAccessMode::Read);
    assert(newGuest && newGuest->Size() == 3);
    dir->Rewind();
    assert(dir->Next(entry) && entry.size == data.size());
    char previous{};
    assert(old->Size() == data.size() && old->Seek(65537, Common::FS::SeekOrigin::SetOrigin));
    assert(old->Read(&previous, 1) == 1 && previous == data[65537]);
    oldStream->seekg(999999);
    assert(oldStream->get() == static_cast<unsigned char>(data[999999]));
    Zar::Unmount();
    assert(!Zar::Active() && !fs::exists(root / "EXEC"));
    replacement.reset();
    newGuest.reset();
    original.reset();
    old.reset();
    oldStream.reset();
    dir.reset();
    fs::remove(archive);
    fs::remove(root);
    std::cout << "Passed synthetic ZAR stream, guest, mmap, concurrency and replacement tests\n";
    if (argc == 3) {
        const auto input = fs::absolute(argv[1]);
        const std::string relative = "EXEC/WAD/PS4_LE/CHALLENGE07.WAD";
        std::ifstream original(fs::path(argv[2]) / relative, std::ios::binary);
        std::string bytes{std::istreambuf_iterator<char>(original), {}};
        assert(bytes.size() > 100000 && Zar::Mount(input));
        Compare(input.parent_path(), bytes, relative);
        Zar::Unmount();
        std::cout << "Passed external ZAR comparison (" << bytes.size() << " bytes)\n";
    }
}
