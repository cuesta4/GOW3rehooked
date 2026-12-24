// SPDX-License-Identifier: GPL-2.0-or-later
// F12: the picture as presented (after the upscaler, the filters and the overlays), as a PNG in _rehooked_/screenshots.
#pragma once
#include <vulkan/vulkan.h>
#include <atomic>
#include "present/hdr.h"

namespace Gow3::Screenshot {
inline std::atomic<bool> wanted{false};  // set by the window, taken by the presenter's next frame
// Presenter thread: copies the pixels (null: the frame could not be read) and encodes them on a thread of its own.
// An HDR10 picture is saved as SDR.
void Take(VkExtent2D size, VkFormat format, const void* pixels, const Hdr::Output* hdr);
void Finish();  // before the process ends: waits for the files still being written
} // namespace Gow3::Screenshot
