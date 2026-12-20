// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <functional>
#include <utility>
#include "orbis/common/types.h"
#include "main/config.h"
struct SDL_Window;

// Vulkan swapchain: the flipped display buffer as the renderer drew it (letterboxed), then the system dialogs (ImGui).
// Presents once per completed VideoOut flip, and continuously while a dialog is open.
namespace Gow3::Presenter {
void Initialize(SDL_Window* window, const Config& config);
// Guest address of the display buffer now on screen (0: none); `bgra` when its memory order is B, G, R, A; `work`: the
// renderer's submit that drew it (GpuThread::FlipWork).
void Flipped(u64 address, bool bgra, u64 frame_id, bool cinematic, u64 work, std::function<void()> on_submitted = {});
// VideoOut gamma (sceVideoOutAdjustColor, 0.1 to 2; 1: none), applied from the next presented frame.
void SetGamma(float gamma);
void BeforeInput();
u64 EndSimulation();
void BeginRender(u64 frame_id);
void EndRender(u64 frame_id);
u64 FrameForFlip();
void UpdateDisplay();
std::pair<u32, u32> WindowSize();
void SetWindowSize(int width, int height);
void Redraw();
s64 TakeVblankCorrection();
// The guest vblanks are locked to the display's refreshes (fixed refresh rate, timing feedback): flips follow them.
bool VblankLocked();
} // namespace Gow3::Presenter
