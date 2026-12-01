// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <string>
#include "ui/imgui_texture.h"

namespace Gow3::TrophyToast {
// Show the unlock notification. The caller can pass the original trophy's decoded PNG.
// Safe to call from the trophy worker thread.
void Show(std::string name = {}, ImGui::RefCountedTexture icon = {});
} // namespace Gow3::TrophyToast
