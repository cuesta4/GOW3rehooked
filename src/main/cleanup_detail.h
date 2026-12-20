// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include "main/cleanup.h"
#include <span>
#include <string_view>

namespace Gow3::Cleanup::Detail {
struct Video {
    const char* name;
    std::uintmax_t bytes;
    std::string_view sha256;
};

bool IsTemporaryVideo(std::string_view name);
std::span<const Video> Videos();
std::span<const unsigned char> BlackVideo();
void DetectLoose(const std::filesystem::path& game);
Preview ScanLoose(const std::filesystem::path& game);
Preview RemoveLoose(const std::filesystem::path& game, Preview expected, std::stop_token stop,
                    std::atomic_uint& verified);
} // namespace Gow3::Cleanup::Detail
