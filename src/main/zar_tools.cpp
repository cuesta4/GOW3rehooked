// SPDX-License-Identifier: GPL-2.0-or-later
#include "main/zar_tools.h"
#include "main/cleanup_detail.h"
#include "main/zar.h"
#include "main/host.h"
#include "main/sha256.h"
#include <chrono>
#ifdef _WIN32
#include <windows.h>
#endif
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <format>
#include <fstream>
#include <limits>
#include <set>
#include <stdexcept>
#include <zarchive/zarchivereader.h>
#include <zarchive/zarchivewriter.h>

namespace Gow3::Zar {
namespace {
namespace fs = std::filesystem;
using Cleanup::Preview;
using Cleanup::Detail::Video;
using Cleanup::Detail::BlackVideo;
constexpr std::string_view movies = "EXEC/CINEMATICS/";

void Require(bool ok, const char* reason) {
    if (!ok) throw std::runtime_error(reason);
}

struct Job {
    std::stop_token stop;
    std::atomic_uint& progress;
    std::vector<char> buffer = std::vector<char>(1024 * 1024);
    void Check() const { Require(!stop.stop_requested(), "Operation canceled"); }
    void Report(unsigned low, unsigned high, uint64_t done, uint64_t total) {
        Check();
        if (total) progress = low + unsigned(double(done) / double(total) * (high-low));
    }

    // ZArchive hashes the serialized footer with the hash field zeroed.
    void CheckArchive(const fs::path& file, unsigned low, unsigned high) {
        _ZARCHIVE::Footer footer{};
        const auto size = fs::file_size(file);
        Require(size >= sizeof(footer), "Missing ZAR footer");
        std::ifstream input(file, std::ios::binary);
        input.exceptions(std::ios::failbit | std::ios::badbit);
        Sha256Digest digest;
        Require(bool(digest), "Cannot initialize SHA-256");
        for (auto left = size-sizeof(footer); left;) {
            auto n = std::min<uint64_t>(buffer.size(), left);
            input.read(buffer.data(), n);
            digest.Add(buffer.data(), n);
            left -= n;
            Report(low, high, size-left, size);
        }
        input.read(reinterpret_cast<char*>(&footer), sizeof(footer));
        uint8_t expected[32];
        std::memcpy(expected, footer.integrityHash, sizeof(expected));
        std::memset(footer.integrityHash, 0, sizeof(expected));
        digest.Add(&footer, sizeof(footer));
        Require(std::ranges::equal(digest.Final(), expected), "ZAR checksum mismatch");
    }
};

// A temporary sibling is the only file written until validation finishes.
struct Staged {
    fs::path path;
    std::FILE* file{};
    bool pending{};
    explicit Staged(const fs::path& output) : path(output) {
        path += std::format(".{}-{}.partial", ThreadId(), std::chrono::steady_clock::now().time_since_epoch().count());
#ifdef _WIN32
        file = _wfopen(path.c_str(), L"wbx");
#else
        file = std::fopen(path.c_str(), "wbx");
#endif
        Require(file != nullptr, "Cannot create temporary archive");
        pending = true;
    }
    Staged(const Staged&) = delete;
    ~Staged() {
        if (file) std::fclose(file);
        std::error_code error;
        if (pending) fs::remove(path, error);
    }
    static void Write(const void* data, size_t n, void* user) {
        auto* out = static_cast<Staged*>(user);
        if (n && std::fwrite(data, 1, n, out->file) != n)
            throw std::runtime_error("Cannot write ZAR, check disk space");
    }
    uint64_t Finish(Job& job) {
        const bool closed = std::fclose(file) == 0;
        file = nullptr;
        Require(closed, "Cannot close archive");
        job.CheckArchive(path, 85, 100);
        job.Check();
        return fs::file_size(path);
    }
    void PublishNew(const fs::path& output) {
#ifdef _WIN32
        Require(MoveFileExW(path.c_str(), output.c_str(), MOVEFILE_WRITE_THROUGH) != 0, "Cannot publish new ZAR");
        pending = false;
#else
        // A hard link atomically refuses to replace an existing destination.
        fs::create_hard_link(path, output);
#endif
    }
};

std::string Name(const fs::path& file) {
    auto encoded = file.generic_u8string();
    return {encoded.begin(), encoded.end()};
}

bool SourcePath(const fs::path& path) {
    if (fs::is_symlink(path)) return false;
#ifdef _WIN32
    if (GetFileAttributesW(path.c_str()) & FILE_ATTRIBUTE_REPARSE_POINT) return false;
#endif
    return true;
}

bool ValidPart(std::string_view name) {
    return !name.empty() && name.size() <= 255 && name != "." && name != ".." &&
           name.find_first_of("/\\:") == name.npos && name.find('\0') == name.npos;
}

bool IncludeRoot(std::string name) {
    for (auto& c : name) if (c >= 'a' && c <= 'z') c -= 32;
    return name == "EBOOT.BIN" || name == "EXEC" || name == "SCE_SYS" || name == "SCE_MODULE" ||
           name == "SCE_DISCMAP.PLT" || name == "SCE_DISCMAP_PATCH.PLT" ||
           name == "ENGLISH" || name == "FRENCH" || name == "SPANISH" || name == "PORTUGUESE" ||
           name == "GERMAN" || name == "ITALIAN" || name == "JAPANESE" || name == "KOREAN" ||
           name == "CHINESE" || name == "TURKISH" || name == "DUTCH" || name == "POLISH" ||
           name == "RUSSIAN" || name == "LATINAMERICANSPANISH";
}

bool IsBlack(ZArchiveReader& reader, ZArchiveNodeHandle node) {
    const auto black = BlackVideo();
    if (reader.GetFileSize(node) != black.size()) return false;
    std::vector<uint8_t> data(black.size());
    return reader.ReadFromFile(node, 0, data.size(), data.data()) == data.size() &&
           std::ranges::equal(black, data);
}

Preview Inspect(ZArchiveReader& reader, std::span<const Video> catalog) {
    Preview result{.archive = true};
    for (const auto& video : catalog) {
        auto node = reader.LookUp(std::string(movies)+video.name, true, false);
        if (node == ZARCHIVE_INVALID_NODE) return {.error = true};
        if (IsBlack(reader, node)) continue;
        if (reader.GetFileSize(node) != video.bytes) return {.error = true};
        result.bytes += video.bytes - BlackVideo().size();
        ++result.count;
    }
    return result;
}

struct Rewrite {
    Job& job;
    ZArchiveReader& input;
    ZArchiveWriter& writer;
    std::set<uint32_t> seen;
    std::set<uint32_t> replacements;
    uint64_t done{}, total{};

    void Walk(const std::string& path, unsigned depth, bool copy) {
        auto dir = input.LookUp(path, false, true);
        Require(depth < 64 && dir != ZARCHIVE_INVALID_NODE && seen.insert(dir).second, "Invalid ZAR tree");
        for (unsigned i = 0; i < input.GetDirEntryCount(dir); ++i) {
            job.Check();
            ZArchiveReader::DirEntry entry{};
            Require(input.GetDirEntry(dir, i, entry) && ValidPart(entry.name), "Invalid ZAR entry");
            auto name = path.empty() ? std::string(entry.name) : path + "/" + std::string(entry.name);
            if (entry.isDirectory) {
                if (copy) Require(writer.MakeDir(name.c_str()), "Cannot copy directory");
                Walk(name, depth+1, copy);
                continue;
            }
            auto node = input.LookUp(name, true, false);
            Require(entry.isFile && node != ZARCHIVE_INVALID_NODE && seen.insert(node).second, "Invalid ZAR node");
            auto size = input.GetFileSize(node);
            if (!copy) {
                if (!replacements.contains(node)) {
                    Require(size <= UINT64_MAX-total, "Invalid ZAR file size");
                    total += size;
                }
                continue;
            }
            Require(writer.StartNewFile(name.c_str()), "Cannot copy ZAR entry");
            if (replacements.contains(node)) {
                writer.AppendData(BlackVideo().data(), BlackVideo().size());
                continue;
            }
            for (uint64_t offset = 0; offset < size;) {
                auto n = std::min<uint64_t>(job.buffer.size(), size-offset);
                Require(input.ReadFromFile(node, offset, n, job.buffer.data()) == n, "Cannot read source archive");
                writer.AppendData(job.buffer.data(), n);
                offset += n;
                done += n;
                job.Report(25, 85, done, total);
            }
        }
    }

    void Run(std::span<const Video> catalog, unsigned count) {
        for (const auto& video : catalog) {
            const auto node = input.LookUp(std::string(movies)+video.name, true, false);
            Require(node != ZARCHIVE_INVALID_NODE, "Missing bonus stream");
            if (IsBlack(input, node)) continue;
            Sha256Digest hash;
            Require(bool(hash), "Cannot initialize SHA-256");
            for (uint64_t offset = 0; offset < video.bytes;) {
                job.Check();
                auto n = std::min<uint64_t>(job.buffer.size(), video.bytes-offset);
                Require(input.ReadFromFile(node, offset, n, job.buffer.data()) == n, "Cannot read bonus stream");
                hash.Add(job.buffer.data(), n);
                offset += n;
            }
            Require(hash.FinalHex() == video.sha256 && replacements.insert(node).second, "Bonus stream mismatch");
            job.Report(15, 25, replacements.size(), count);
        }
        Require(replacements.size() == count, "Bonus streams changed");
        Walk("", 0, false);
        seen.clear();
        Walk("", 0, true);
        writer.Finalize();
    }
};

Preview RewriteArchive(const fs::path& path, Preview expected, Job& job, std::span<const Video> catalog) {
    Require(SourcePath(path) && fs::hard_link_count(path) == 1, "Expected a local game archive");
    auto timestamp = fs::last_write_time(path);
    auto size = fs::file_size(path);
    job.CheckArchive(path, 0, 15);
    std::unique_ptr<ZArchiveReader> reader(ZArchiveReader::OpenFromFile(path));
    Require(bool(reader), "Cannot read game archive");
    auto result = Inspect(*reader, catalog);
    Require(!result.error && !expected.error && result.count && result.count == expected.count &&
            result.bytes == expected.bytes && expected.archive, "Changed cleanup selection");
    // Even without compression, deleting the eligible data cannot save more
    // than its original size. The temporary archive must coexist with the old one.
    if (size > result.bytes && fs::space(path.parent_path()).available < size - result.bytes)
        return {.error = true, .insufficient_space = true};
    Staged staged(path);
    ZArchiveWriter writer([](int32_t, void*) {}, Staged::Write, &staged);
    Rewrite{job, *reader, writer, {}, {}}.Run(catalog, result.count);
    reader.reset();
    auto after = staged.Finish(job);
    Require(after < size, "Archive rewrite would not free space");
    Require(Zar::Replace(staged.path, path, [&](ZArchiveReader& check) {
        auto verified = Inspect(check, catalog);
        Require(!verified.error && !verified.count, "Invalid replacement videos");
        Require(SourcePath(path) && fs::hard_link_count(path) == 1 && fs::file_size(path) == size &&
                fs::last_write_time(path) == timestamp, "Archive changed while copying");
        job.Check();
        return true;
    }), "Cannot replace ZAR");
    staged.pending = false;
    result.bytes = size - after;
    job.progress = 100;
    return result;
}
} // namespace

PackResult Pack(const fs::path& game, const fs::path& output, std::stop_token stop, std::atomic_uint& percent) {
    Job job{stop, percent};
    Require(!Zar::Active() && game.is_absolute() && output.is_absolute() &&
            !fs::exists(output) && fs::is_regular_file(game / "eboot.bin") && fs::is_directory(game / "EXEC"),
            "Expected an unpacked game and a new archive path");
    std::vector<fs::path> paths;
    uint64_t total{};
    for (fs::recursive_directory_iterator it(game), end; it != end; ++it) {
        job.Check();
        const auto& p = it->path();
        if (!it.depth() && !IncludeRoot(Name(p.filename()))) {
            it.disable_recursion_pending();
            continue;
        }
        Require(SourcePath(p) && ValidPart(Name(p.filename())) && it.depth() < 64, "Unsupported game path");
        if (it->is_regular_file()) {
            // Keep interrupted cleanup files available for recovery on the host.
            if (p.parent_path() == game / "EXEC/CINEMATICS" &&
                Cleanup::Detail::IsTemporaryVideo(Name(p.filename()))) continue;
            auto n = it->file_size();
            Require(n <= UINT64_MAX-total, "Installation too large");
            total += n;
        } else Require(it->is_directory(), "Unsupported game file");
        paths.push_back(p);
    }
    if (auto available = fs::space(output.parent_path()).available;
        available <= total || available-total < total/100 + 1048576)
        return {.error = true, .insufficient_space = true};
    std::sort(paths.begin(), paths.end());
    Staged staged(output);
    ZArchiveWriter writer([](int32_t, void*) {}, Staged::Write, &staged);
    uint64_t done{};
    unsigned count{};
    for (const auto& p : paths) {
        job.Check();
        auto name = Name(p.lexically_relative(game));
        if (fs::is_directory(p)) {
            Require(writer.MakeDir(name.c_str()), "Cannot create ZAR directory");
            continue;
        }
        auto stamp = fs::last_write_time(p);
        auto size = fs::file_size(p);
        Require(SourcePath(p) && writer.StartNewFile(name.c_str()), "Cannot create ZAR file");
        std::ifstream input(p, std::ios::binary);
        input.exceptions(std::ios::failbit | std::ios::badbit);
        for (auto left = size; left;) {
            auto n = std::min<uint64_t>(job.buffer.size(), left);
            input.read(job.buffer.data(), n);
            writer.AppendData(job.buffer.data(), n);
            left -= n;
            done += n;
            job.Report(0, 85, done, total);
        }
        Require(stamp == fs::last_write_time(p) && size == fs::file_size(p), "Game data changed during compression");
        ++count;
    }
    writer.Finalize();
    auto size = staged.Finish(job);
    {
        std::unique_ptr<ZArchiveReader> reader(ZArchiveReader::OpenFromFile(staged.path));
        Require(reader && reader->IsFile(reader->LookUp("eboot.bin")) &&
                reader->IsDirectory(reader->LookUp("EXEC")), "Missing game data in ZAR");
    }
    job.Check();
    staged.PublishNew(output);
    percent = 100;
    return {.count = count, .bytes = size};
}

} // namespace Gow3::Zar

namespace Gow3::Cleanup {
using namespace Detail;
namespace fs = std::filesystem;

void DetectPlaceholders(const fs::path& game) {
    if (!Zar::Active()) return DetectLoose(game);
    auto reader = Zar::Reader(game);
    videos_disabled = !reader || std::ranges::any_of(Videos(), [&](const Video& item) {
        auto node = reader->LookUp(std::string(Zar::movies)+item.name, true, false);
        return node != ZARCHIVE_INVALID_NODE && Zar::IsBlack(*reader, node);
    });
}

Preview Scan(const fs::path& game) {
    if (!Zar::Active()) return ScanLoose(game);
    auto reader = Zar::Reader(game);
    if (!menu_ready || !reader) return {.error = true};
    return Zar::Inspect(*reader, Videos());
}

Preview RemoveConfirmed(const fs::path& game, Preview expected, std::stop_token stop, std::atomic_uint& verified) {
    if (!expected.archive && !Zar::Active()) return RemoveLoose(game, expected, stop, verified);
    auto archive = Zar::Archive();
    if (!expected.archive || !menu_ready || archive.parent_path() != game) return {.error = true};
    Zar::Job job{stop, verified};
    auto result = Zar::RewriteArchive(archive, expected, job, Videos());
    if (result.error) return result;
    videos_disabled = true;
    return result;
}
} // namespace Gow3::Cleanup
