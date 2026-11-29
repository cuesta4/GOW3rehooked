// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <cstdint>
#include <filesystem>

// R_UI.PROMPTS.WAD from the game's own R_UI.WAD and R_LANG_EN.WAD (prompt_wad.cpp; the art comes from tools/prompt-models).
namespace Gow3::PromptModels {
// The G3_PROMPTS record's version: raise it whenever the generated meshes or textures change, so older files are made again.
inline constexpr std::uint32_t kFormat = 2;
inline constexpr std::uint32_t kUiWadSize = 0x1a812d0;
inline constexpr std::uint32_t kVariantCount = 19;

// Writes `output`; false (logged) when `ui_wad` is not the supported CUSA01715 R_UI.WAD or a source is unreadable.
bool BuildWad(const std::filesystem::path& ui_wad, const std::filesystem::path& output);
void EncodeBc1Block(const std::uint8_t (&texels)[16][3], std::uint8_t* out);
}
