// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <filesystem>
#include <string_view>

// The 3D interaction prompts of R_UI for Xbox controllers and the keyboard (tools/prompt-models). R_UI.PROMPTS.WAD in
// _rehooked_/textures replaces R_UI.WAD: it adds Xbox (MX_) and keyboard (MK_) versions of the prompt meshes and the
// G3_PROMPTS record. The native HUD keeps drawing its own meshes; their parts take the variant's vertex streams and
// segment when the prompt device changes, and their textures are uploaded again.
namespace Gow3::PromptModels {
inline constexpr std::string_view WadName = "R_UI.PROMPTS.WAD";
inline constexpr std::string_view WadPath = "EXEC/WAD/PS4_LE/R_UI.WAD";

// The override for R_UI.WAD (`relative_path` under the game folder), or empty when there is none or it does not match.
std::filesystem::path FindWad(const std::filesystem::path& game, std::string_view relative_path);
// The game's main thread, before each frame: follows the prompt device and the keyboard bindings.
void Update();
}
