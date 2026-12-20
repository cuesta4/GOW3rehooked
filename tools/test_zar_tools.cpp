// SPDX-License-Identifier: GPL-2.0-or-later
#include "main/zar_tools.h"
#include "main/zar.h"

#include <cassert>
#include <chrono>
#include <fstream>
#include <iostream>
#include <random>
#include <zarchive/zarchivereader.h>

int main() {
    namespace fs = std::filesystem;
    using namespace Gow3;
    const auto root = fs::temp_directory_path() / std::to_string(
        std::chrono::steady_clock::now().time_since_epoch().count());
    if (!fs::create_directory(root)) return 1;
    const auto movie = root / "EXEC/CINEMATICS";
    const auto loose = movie / "A.BSF";
    const auto archive = root / "game.zar";
    fs::create_directories(movie);
    fs::create_directory(root / "_rehooked_");
    std::ofstream(root / "_rehooked_/private.txt") << "private";
    std::ofstream(root / "eboot.bin") << "executable";
    std::mt19937 rnd(345);
    std::vector<char> data(2 * 1024 * 1024);
    for (auto& c : data) c = char(rnd() % 256);
    std::ofstream(loose, std::ios::binary).write(data.data(), data.size());

    std::atomic_uint percent{};
    std::stop_source canceled;
    canceled.request_stop();
    bool rejected = false;
    try { Zar::Pack(root, archive, canceled.get_token(), percent); }
    catch (const std::runtime_error&) { rejected = true; }
    assert(rejected && !fs::exists(archive));
    const auto packed = Zar::Pack(root, archive, {}, percent);
    assert(percent == 100 && !packed.error && packed.count == 2 && fs::file_size(loose) == data.size());
    rejected = false;
    try { Zar::Pack(root, archive, {}, percent); }
    catch (const std::runtime_error&) { rejected = true; }
    assert(rejected && fs::file_size(archive) == packed.bytes && Zar::Mount(archive));
    assert(Zar::Reader(root)->LookUp("_rehooked_") == ZARCHIVE_INVALID_NODE);
    assert(Zar::Open(root / "eboot.bin")->get() == 'e');
    auto source = Zar::Open(loose);
    const std::vector<char> round_trip{std::istreambuf_iterator<char>(*source), {}};
    assert(round_trip == data);
    source.reset();
    Zar::Unmount();

    for (const auto& path : {archive, root / "_rehooked_/private.txt", root / "_rehooked_", loose,
                            movie, root / "EXEC", root / "eboot.bin", root}) fs::remove(path);
    std::cout << "Passed ZAR packing, cancellation, output protection and round-trip tests\n";
}
