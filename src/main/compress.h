// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>

// Windows' own per-file compression (what `compact /exe:xpress16k` sets). Reads decompress in memory; a file opened for
// writing goes back to its normal size.
namespace Gow3::Compress {
struct Progress {
    std::atomic<std::uint64_t> done, total; // bytes of the files to change
    std::atomic<bool> cancel;               // stops after the files being changed
};
struct Result {
    std::uint64_t before{}, after{}; // bytes on disk of all the game files
    size_t failed{};
};
// Compresses the game folder, or restores its normal size. The port's own folder is left out: it is rewritten often.
Result Run(const std::filesystem::path& game, bool compress, Progress& progress);
} // namespace Gow3::Compress
