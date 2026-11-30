// SPDX-License-Identifier: GPL-2.0-or-later
#include "debug/dump_archive.h"
#include <zstd.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <format>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <utility>
#include <vector>
#include "main/host.h"

namespace Gow3::DumpArchive {
namespace {
constexpr int kZstdLevel = 3; // matches the project's zstd compression level (shader_cache.cpp)
constexpr size_t kTarBlock = 512;
constexpr size_t kPartBytes = 24'000'000;  // archive bytes per .zip: GitHub takes attachments up to 25 MB

struct Entry {
    std::string name;
    std::vector<u8> data;
    std::uint64_t mtime = 0;
};

constexpr std::array<const char*, 4> kKindNames{"session", "F9", "glitch", "trace"};

struct Batch {
    std::vector<Entry> entries;
    std::filesystem::path path;  // named on first use, cleared once written
};

std::mutex archive_mutex;
std::mutex flush_mutex;
std::array<Batch, kKindNames.size()> batches;
std::unordered_set<std::string> staged;  // every entry name of this run

// Part `n` (from 1) of an archive too big for one .zip: GOW3-<kind>-<stamp>.part<n>.zip.
std::filesystem::path PartPath(std::filesystem::path archive, u32 n) { return archive.replace_extension(std::format(".part{}.zip", n)); }

const std::filesystem::path& PathLocked(Kind kind) {
    std::filesystem::path& path = batches[size_t(kind)].path;
    if (!path.empty()) return path;
    std::tm tm{};
    Gow3::LocalTime(tm, std::time(nullptr));
    char stamp[32];
    std::strftime(stamp, sizeof(stamp), "%Y-%m-%d_%H-%M-%S", &tm);
    const std::filesystem::path dir = PortDirectory();
    const auto taken = [&](const std::filesystem::path& p) {
        std::error_code ec;
        if (std::filesystem::exists(p, ec) || std::filesystem::exists(PartPath(p, 1), ec)) return true;
        for (const Batch& b : batches)
            if (b.path == p) return true;
        return false;
    };
    std::filesystem::path candidate = dir / std::format("GOW3-{}-{}.zip", kKindNames[size_t(kind)], stamp);
    for (u32 suffix = 2; taken(candidate); ++suffix) candidate = dir / std::format("GOW3-{}-{}-{}.zip", kKindNames[size_t(kind)], stamp, suffix);
    return path = std::move(candidate);
}

std::string NormalizeName(std::string_view raw) {
    std::string s;
    s.reserve(raw.size());
    for (char c : raw) s.push_back(c == '\\' ? '/' : c);
    while (s.starts_with("./")) s.erase(0, 2);
    while (!s.empty() && s.front() == '/') s.erase(0, 1);
    return s;
}

size_t AlignBlock(size_t n) { return (n + kTarBlock - 1) & ~(kTarBlock - 1); }

void WriteOctal(char* dst, size_t width, std::uint64_t value) {
    // Standard ustar NUL-terminated octal field (width - 1 digits + trailing NUL).
    std::memset(dst, '0', width - 1);
    dst[width - 1] = '\0';
    for (size_t i = width - 1; i > 0; --i) {
        dst[i - 1] = char('0' + (value & 7));
        value >>= 3;
    }
}

bool SplitUstarPath(const std::string& path, std::string& prefix, std::string& name) {
    if (path.size() <= 100) {
        prefix.clear();
        name = path;
        return true;
    }
    if (path.size() > 256) return false;
    // Find a '/' split where prefix <= 155 and suffix <= 100.
    const size_t min_split = path.size() > 100 ? path.size() - 101 : 0;
    size_t pos = path.rfind('/', 155);
    while (pos != std::string::npos && pos >= min_split) {
        if (pos <= 155 && (path.size() - pos - 1) <= 100 && (path.size() - pos - 1) > 0) {
            prefix = path.substr(0, pos);
            name = path.substr(pos + 1);
            return true;
        }
        if (pos == 0) break;
        pos = path.rfind('/', pos - 1);
    }
    return false;
}

void AppendTarHeader(std::vector<u8>& tar, const std::string& name, const std::string& prefix, char typeflag,
                     std::uint64_t size, std::uint64_t mtime) {
    std::array<u8, kTarBlock> hdr{};
    std::memcpy(hdr.data() + 0, name.data(), std::min<size_t>(name.size(), 100));
    WriteOctal(reinterpret_cast<char*>(hdr.data() + 100), 8, 0644);
    WriteOctal(reinterpret_cast<char*>(hdr.data() + 108), 8, 0);
    WriteOctal(reinterpret_cast<char*>(hdr.data() + 116), 8, 0);
    WriteOctal(reinterpret_cast<char*>(hdr.data() + 124), 12, size);
    WriteOctal(reinterpret_cast<char*>(hdr.data() + 136), 12, mtime);
    std::memset(hdr.data() + 148, ' ', 8); // checksum placeholder during summation
    hdr[156] = static_cast<u8>(typeflag);
    std::memcpy(hdr.data() + 257, "ustar", 6);
    hdr[263] = '0';
    hdr[264] = '0';
    if (!prefix.empty()) std::memcpy(hdr.data() + 345, prefix.data(), std::min<size_t>(prefix.size(), 155));
    unsigned sum = 0;
    for (u8 b : hdr) sum += b;
    WriteOctal(reinterpret_cast<char*>(hdr.data() + 148), 7, sum);
    hdr[155] = ' ';
    tar.insert(tar.end(), hdr.begin(), hdr.end());
}

void AppendTarEntry(std::vector<u8>& tar, const Entry& e) {
    std::string prefix, name;
    if (!SplitUstarPath(e.name, prefix, name)) {
        // PAX extended header ('x') for paths that exceed ustar limits or have no slash split.
        std::string rec = std::format(" path={}\n", e.name);
        size_t total = rec.size() + 3;
        while (true) {
            std::string line = std::to_string(total) + rec;
            if (line.size() == total) {
                rec = std::move(line);
                break;
            }
            total = rec.size() + std::to_string(total).size();
        }
        AppendTarHeader(tar, "PaxHeader", {}, 'x', rec.size(), e.mtime);
        tar.insert(tar.end(), rec.begin(), rec.end());
        tar.resize(AlignBlock(tar.size()), 0);
        name = e.name.substr(0, 100);
        prefix.clear();
    }
    AppendTarHeader(tar, name, prefix, '0', e.data.size(), e.mtime);
    if (!e.data.empty()) {
        tar.insert(tar.end(), e.data.begin(), e.data.end());
        tar.resize(AlignBlock(tar.size()), 0);
    }
}

bool CompressZstd(const std::vector<u8>& tar, std::vector<u8>& out) {
    struct CCtxGuard {
        ZSTD_CCtx* c = ZSTD_createCCtx();
        ~CCtxGuard() { ZSTD_freeCCtx(c); }
    } ctx;
    if (!ctx.c) return false;
    if (ZSTD_isError(ZSTD_CCtx_setParameter(ctx.c, ZSTD_c_compressionLevel, kZstdLevel))) return false;
    if (ZSTD_isError(ZSTD_CCtx_setPledgedSrcSize(ctx.c, tar.size()))) return false;
    out.clear();
    std::vector<u8> out_buf(ZSTD_CStreamOutSize());
    ZSTD_inBuffer in{tar.data(), tar.size(), 0};
    while (true) {
        ZSTD_outBuffer ob{out_buf.data(), out_buf.size(), 0};
        const size_t remaining = ZSTD_compressStream2(ctx.c, &ob, &in, ZSTD_e_end);
        if (ZSTD_isError(remaining)) return false;
        out.insert(out.end(), out_buf.data(), out_buf.data() + ob.pos);
        if (remaining == 0 && in.pos == in.size) return true;
    }
}

bool WriteFileAtomic(const std::filesystem::path& path, const std::vector<u8>& bytes) {
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
#ifdef _WIN32
    const std::filesystem::path temp = path.wstring() + L".tmp";
    FILE* f = _wfopen(temp.c_str(), L"wb");
#else
    auto temp = path;
    temp += ".tmp";
    FILE* f = std::fopen(temp.c_str(), "wb");
#endif
    if (!f) return false;
    bool ok = std::fwrite(bytes.data(), 1, bytes.size(), f) == bytes.size();
    if (std::fclose(f) != 0) ok = false;
    if (!ok || !Gow3::ReplaceFile(temp, path)) {
        std::filesystem::remove(temp, ec);
        return false;
    }
    return true;
}

u32 Crc32(std::span<const u8> bytes) {
    static const auto table = [] {
        std::array<u32, 256> t{};
        for (u32 i = 0; i < 256; ++i) {
            u32 c = i;
            for (int k = 0; k < 8; ++k) c = c & 1 ? 0xEDB88320u ^ c >> 1 : c >> 1;
            t[i] = c;
        }
        return t;
    }();
    u32 c = ~0u;
    for (u8 b : bytes) c = table[(c ^ b) & 0xFF] ^ c >> 8;
    return ~c;
}

// A .zip holding `data` as its one entry `name`, stored (the bytes are compressed already).
std::vector<u8> StoredZip(const std::string& name, std::span<const u8> data) {
    std::tm tm{};
    Gow3::LocalTime(tm, std::time(nullptr));
    const u32 time = u32(tm.tm_hour << 11 | tm.tm_min << 5 | tm.tm_sec / 2), date = u32((tm.tm_year - 80) << 9 | (tm.tm_mon + 1) << 5 | tm.tm_mday);
    const u32 crc = Crc32(data), size = u32(data.size()), n = u32(name.size());
    std::vector<u8> z;
    z.reserve(30 + 46 + 22 + 2 * n + size);
    const auto put = [&](u32 v, int bytes) {
        for (int i = 0; i < bytes; ++i) z.push_back(u8(v >> 8 * i));
    };
    const auto header = [&](u32 signature, bool central) {  // local file header, or central directory record of the entry at 0
        put(signature, 4);
        if (central) put(10, 2);  // made by: version 1.0
        put(10, 2), put(0, 2), put(0, 2), put(time, 2), put(date, 2), put(crc, 4), put(size, 4), put(size, 4), put(n, 2), put(0, 2);
        if (central) put(0, 2), put(0, 2), put(0, 2), put(0, 4), put(0, 4);
        z.insert(z.end(), name.begin(), name.end());
    };
    header(0x04034b50, false);
    z.insert(z.end(), data.begin(), data.end());
    const u32 central = u32(z.size());
    header(0x02014b50, true);
    const u32 central_size = u32(z.size()) - central;
    put(0x06054b50, 4), put(0, 4), put(1, 2), put(1, 2), put(central_size, 4), put(central, 4), put(0, 2);
    return z;
}

bool ReadWholeFile(const std::filesystem::path& path, std::vector<u8>& out) {
#ifdef _WIN32
    FILE* f = _wfopen(path.c_str(), L"rb");
#else
    FILE* f = std::fopen(path.c_str(), "rb");
#endif
    if (!f) return false;
#ifdef _WIN32
    constexpr auto seek = _fseeki64;
    constexpr auto tell = _ftelli64;
#else
    constexpr auto seek = fseeko;
    constexpr auto tell = ftello;
#endif
    if (seek(f, 0, SEEK_END) != 0) {
        std::fclose(f);
        return false;
    }
    const long long size = tell(f);
    if (size < 0 || seek(f, 0, SEEK_SET) != 0) {
        std::fclose(f);
        return false;
    }
    out.resize(static_cast<size_t>(size));
    const size_t read = size > 0 ? std::fread(out.data(), 1, out.size(), f) : 0;
    std::fclose(f);
    return read == out.size();
}

// The compressed archive: GOW3-<kind>-<stamp>.dmp stored in GOW3-<kind>-<stamp>.zip or, past kPartBytes, its pieces .dmp.001,
// .002... stored one per part (joined back in order, they make the .dmp).
bool WriteArchive(const std::vector<u8>& zst, const std::filesystem::path& archive) {
    const size_t parts = std::max<size_t>(1, (zst.size() + kPartBytes - 1) / kPartBytes);
    const std::string dmp = std::filesystem::path(archive).replace_extension(".dmp").filename().string();
    for (size_t i = 0; i < parts; ++i) {
        const std::span<const u8> piece(zst.data() + i * kPartBytes, std::min(kPartBytes, zst.size() - i * kPartBytes));
        if (parts == 1) return WriteFileAtomic(archive, StoredZip(dmp, piece));
        if (!WriteFileAtomic(PartPath(archive, u32(i + 1)), StoredZip(std::format("{}.{:03}", dmp, i + 1), piece))) return false;
    }
    std::error_code ec;
    std::filesystem::remove(archive, ec);  // the single .zip of a failed smaller attempt
    return true;
}

} // namespace

std::filesystem::path Path(Kind kind) {
    std::scoped_lock lock(archive_mutex);
    return PathLocked(kind);
}

bool Contains(std::string_view name) {
    std::scoped_lock lock(archive_mutex);
    return staged.contains(NormalizeName(name));
}

void Add(std::string_view name, const void* data, size_t size, Kind kind) {
    std::string normalized = NormalizeName(name);
    if (normalized.empty()) return;
    const auto* bytes = static_cast<const u8*>(data);
    std::vector<u8> copy(bytes, data ? bytes + size : bytes);
    const std::uint64_t mtime = static_cast<std::uint64_t>(std::max<std::time_t>(0, std::time(nullptr)));
    std::scoped_lock lock(archive_mutex);
    staged.insert(normalized);
    PathLocked(kind);
    batches[size_t(kind)].entries.push_back({std::move(normalized), std::move(copy), mtime});
}

bool AdoptFile(std::string_view name, const std::filesystem::path& file, Kind kind) {
    std::error_code ec;
    if (file.empty() || !std::filesystem::is_regular_file(file, ec)) return false;
    std::vector<u8> bytes;
    if (!ReadWholeFile(file, bytes)) return false;
    Add(name, bytes.data(), bytes.size(), kind);
    std::filesystem::remove(file, ec);
    return true;
}

bool Flush(Kind kind) {
    std::scoped_lock io_lock(flush_mutex);
    std::vector<Entry> batch;
    std::filesystem::path path;
    {
        std::scoped_lock lock(archive_mutex);
        Batch& b = batches[size_t(kind)];
        if (b.entries.empty()) return true;
        batch.swap(b.entries);
        path = std::exchange(b.path, {});
    }
    size_t bytes = kTarBlock * 2;
    for (const Entry& e : batch) bytes += kTarBlock * 2 + AlignBlock(e.data.size());
    std::vector<u8> tar;
    tar.reserve(bytes);
    for (const Entry& e : batch) AppendTarEntry(tar, e);
    tar.resize(tar.size() + kTarBlock * 2, 0);  // standard TAR end-of-archive (two 512-byte zero blocks)
    std::vector<u8> zst;
    if (CompressZstd(tar, zst) && WriteArchive(zst, path)) return true;
    Log(std::format("Debug report: writing {} failed; its {} entries stay for the next flush", path.filename().string(), batch.size()));
    std::scoped_lock lock(archive_mutex);
    Batch& b = batches[size_t(kind)];
    b.entries.insert(b.entries.begin(), std::make_move_iterator(batch.begin()), std::make_move_iterator(batch.end()));
    b.path = std::move(path);  // the entries staged meanwhile join the same archive
    return false;
}

bool Flush() {
    bool ok = true;
    for (size_t k = 0; k < kKindNames.size(); ++k) ok &= Flush(Kind(k));
    return ok;
}
} // namespace Gow3::DumpArchive
