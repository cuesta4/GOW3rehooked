// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

#include <SDL3/SDL_joystick.h>
#include <SDL3/SDL_video.h>

namespace Gow3::LiveInput {
void SetWindow(SDL_WindowID id);
SDL_JoystickID Gamepad();
}
