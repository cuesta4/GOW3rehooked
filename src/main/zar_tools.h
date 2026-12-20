// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <stop_token>

namespace Gow3::Zar {
struct PackResult {
    unsigned count{};
    std::uintmax_t bytes{};
    bool error{};
    bool insufficient_space{};
};

// Pack to a new path while keeping the source installation.
PackResult Pack(const std::filesystem::path& game, const std::filesystem::path& output,
                std::stop_token stop, std::atomic_uint& percent);
} // namespace Gow3::Zar
