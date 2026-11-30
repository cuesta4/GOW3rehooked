// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <string>
#include <string_view>

namespace Gow3::ControlsUi {
enum class Tab { Tools, Controls, Cheats, Help, Count };

// Opens the Controls and Extras screen over the game (any thread). The pad and the keyboard belong to it until it is closed.
void Open(Tab tab, bool from_title);
// The cap label of a keyboard key or mouse button by its input config name ("kp8" -> "NUM 8"); empty when unknown.
std::string KeyLabel(std::string_view token);
}
