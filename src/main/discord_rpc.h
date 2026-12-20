// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <cstdint>
#include <string_view>

namespace Gow3::Discord {
std::uint64_t TakeSaveAccess(std::string_view mount);
void SetSaveMetadata(std::uint64_t session, std::string_view time, std::string_view difficulty);
void SetDisplay(bool area_image, bool play_time, bool difficulty);
bool AreaImage();
bool PlayTime();
bool Difficulty();
bool SetEnabled(bool enabled);
void Shutdown();
void FileOpened(std::string_view path);
} // namespace Gow3::Discord
