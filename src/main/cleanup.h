// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <stop_token>

namespace Gow3::Cleanup {
struct Preview {
    unsigned count{};
    std::uintmax_t bytes{};
    bool error{};
    unsigned retained{};
    bool archive{}, insufficient_space{};
};

inline std::atomic_bool menu_ready{}, videos_disabled{};
void DetectPlaceholders(const std::filesystem::path& game);
Preview Scan(const std::filesystem::path& game);
Preview RemoveConfirmed(const std::filesystem::path& game, Preview expected, std::stop_token stop,
                        std::atomic_uint& verified);
} // namespace Gow3::Cleanup
