// SPDX-License-Identifier: GPL-2.0-or-later
#include "main/zar_tools.cpp"

#include <cassert>
#include <chrono>
#include <fstream>
#include <iostream>
#include <random>
#include <zarchive/zarchivereader.h>

namespace Gow3 {
void TryLog(std::string_view) {}
bool ReplaceFile(const std::filesystem::path& from, const std::filesystem::path& to) {
#ifdef _WIN32
    return MoveFileExW(from.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    return std::rename(from.c_str(), to.c_str()) == 0;
#endif
}
}


int main() {
    namespace fs = std::filesystem;
    using namespace Gow3;
    const auto root = fs::temp_directory_path() / std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    if (!fs::create_directory(root)) return 1;
    const auto movie = root / "EXEC/CINEMATICS";
    const auto loose = movie / "A.BSF";
    const auto recoverable = movie / "BONUSAUDIO.BSF.rehooked.123-456.tmp.original";
    const auto staging = movie / "BONUSAUDIO.BSF.rehooked.123-456.tmp";
    const auto extra = movie / "A.BSF.rehooked.123-456.tmp.original";
    const auto archive = root / "game.zar";
    fs::create_directories(movie);
    fs::create_directory(root / "_rehooked_");
    std::ofstream(root / "_rehooked_/private.txt") << "private";
    std::ofstream(root / "eboot.bin") << "executable";
    std::mt19937 rnd(345);
    std::vector<char> data(2 * 1024 * 1024);
    for (auto& c : data) c = char(rnd() % 256);
    std::ofstream(loose, std::ios::binary).write(data.data(), data.size());

    for (const auto& file : {recoverable, staging, extra}) std::ofstream(file) << "backup";

    Sha256Digest digest;
    assert(digest);
    digest.Add(data.data(), data.size());
    const auto hex = digest.FinalHex();
    Cleanup::Detail::Video catalog[]{{"A.BSF", data.size(), hex}};

    std::atomic_uint percent{};
    std::stop_source canceled;
    canceled.request_stop();
    bool rejected = false;
    try { Zar::Pack(root, archive, canceled.get_token(), percent); }
    catch (const std::runtime_error&) { rejected = true; }
    assert(rejected && !fs::exists(archive));
    const auto packed = Zar::Pack(root, archive, {}, percent);
    assert(percent == 100 && !packed.error && packed.count == 3 && fs::file_size(loose) == data.size());
    rejected = false;
    try { Zar::Pack(root, archive, {}, percent); }
    catch (const std::runtime_error&) { rejected = true; }
    assert(rejected && fs::file_size(archive) == packed.bytes && Zar::Mount(archive));
    auto active = Zar::Reader(root);
    assert(active && active->LookUp("_rehooked_") == ZARCHIVE_INVALID_NODE);
    assert(active->LookUp("EXEC/CINEMATICS/" + recoverable.filename().string()) == ZARCHIVE_INVALID_NODE);
    assert(active->LookUp("EXEC/CINEMATICS/" + staging.filename().string()) == ZARCHIVE_INVALID_NODE);
    assert(active->IsFile(active->LookUp("EXEC/CINEMATICS/" + extra.filename().string())));
    assert(fs::exists(recoverable) && fs::exists(staging));
    assert(Zar::Open(root / "eboot.bin")->get() == 'e');
    auto source = Zar::Open(loose);
    const std::vector<char> round_trip{std::istreambuf_iterator<char>(*source), {}};
    assert(round_trip == data);
    auto before = Zar::Inspect(*active, catalog);
    assert(before.count == 1 && before.archive);
    Zar::Job job{{}, percent};
    job.CheckArchive(archive, 0, 100);
    std::stop_source cancellation;
    cancellation.request_stop();
    Zar::Job stopped{cancellation.get_token(), percent};
    rejected = false;
    try { Zar::RewriteArchive(archive, before, stopped, catalog); } catch (const std::exception&) { rejected = true; }
    assert(rejected && fs::file_size(archive) == packed.bytes);
    assert(Zar::Reader(root) == active && Zar::Size(loose) == data.size());
    catalog[0].sha256 = "bad";
    rejected = false;
    try { Zar::RewriteArchive(archive, before, job, catalog); } catch (const std::exception&) { rejected = true; }
    assert(rejected && fs::file_size(archive) == packed.bytes);
    assert(Zar::Reader(root) == active && Zar::Size(loose) == data.size());
    catalog[0].sha256 = hex;
    auto result = Zar::RewriteArchive(archive, before, job, catalog);
    assert(result.bytes == packed.bytes - fs::file_size(archive) && result.bytes > 0 && result.count == 1);
    auto cleaned = Zar::Reader(root);
    assert(cleaned && cleaned != active && Zar::Archive() == archive);
    auto after = Zar::Inspect(*cleaned, catalog);
    assert(!after.error && after.count == 0);
    assert(Zar::Inspect(*active, catalog).count == 1);
    assert(Zar::Size(loose) == Cleanup::Detail::BlackVideo().size());
    assert(fs::file_size(loose) == data.size());
    source->seekg(1024 * 1024 + 1);
    assert(source->get() == static_cast<unsigned char>(data[1024 * 1024 + 1]));
    assert(Zar::Open(root / "eboot.bin")->get() == 'e');
    source.reset();
    active.reset();
    cleaned.reset();
    Zar::Unmount();

    for (const auto& path : {archive, root / "_rehooked_/private.txt", root / "_rehooked_", loose, recoverable, staging, extra,
                            movie, root / "EXEC", root / "eboot.bin", root}) fs::remove(path);
    std::cout << "Passed ZAR packing, verified cleanup, cancellation and live reader tests\n";
}
