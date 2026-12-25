// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <filesystem>
#include <string_view>

// The Cut Content toggle: Blade of Olympus moves left out of the game. While it is on, the hero loads from
// _rehooked_/wads/R_HERO0x.CUT.WAD (cut_wad.h), made on its first use. Turning it on for the first time therefore needs
// the hero to load again (a restart); from then on toggling applies at once.
namespace Gow3::CutContent {
// The override for a hero's WAD (`relative_path` under the game folder), or empty.
std::filesystem::path FindWad(const std::filesystem::path& game, std::string_view relative_path);
// The game's main thread, before each frame: applies the switches to the loaded hero.
void Update();
}
