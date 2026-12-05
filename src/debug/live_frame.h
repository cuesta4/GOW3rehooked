// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <atomic>
#include <functional>
#include "orbis/common/types.h"

namespace Gpu {
class Renderer;
struct Stats;
}

namespace Gow3::Hdr { struct Output; }

// The picture for tools/gowscope (exported as gow3_frame() / gow3_frame_request()): freeze the game on a frame, draw that
// frame again traced (every draw's targets, shaders, textures, buffers, constants, PM4 address, and what it wrote inside a
// probe rectangle), stop it after draw N, and write render targets, bound textures and the swapchain image as PNG files.
// Outside a request every hook below costs one relaxed load.
namespace Gow3::LiveFrame {
enum : u32 { kCapture = 1, kToolFrozen = 2, kScreen = 4, kManualFrozen = 8, kDumpRequested = 16, kFrozen = kToolFrozen | kManualFrozen };
inline std::atomic<u32> active{0};
inline bool Wanted(u32 what) { return active.load(std::memory_order_relaxed) & what; }

// GPU thread, around each Render: a pending capture traces that frame and takes what it drew.
void Begin(Gpu::Stats& stats);
void End(Gpu::Renderer& r, Gpu::Stats& stats);
// Game thread, in GpuThread::Submit before the frame is queued, while kFrozen: holds the frame and runs `render` (the held
// frame drawn again, nothing executed for the guest) for each capture, until thawed, stepped or the freeze expires.
// Returns true if F9 requested a normal dump starting with this submit.
bool Hold(u64 submit_id, const std::function<void()>& render);
// Debug keyboard controls on the window thread. F2 toggles the manual pause and the arrow steps it.
void ToggleManualPause();
bool AdvanceManualFrame();
bool RequestDump();  // Queues F9 and returns true if it released the manual pause.
// Game thread, in the frame step: the step for a frame released from a hold or stepped, instead of the hold's wall time
// (-1: none, 0: the last running step, else seconds from frame step --dt).
float TakeResumeDt();
// Wakes any blocked Hold when the GPU thread shuts down.
void Shutdown();
// Lock-free freeze trigger callable from any thread (including vectored exception handlers).
void TriggerFreeze(u32 timeout_ms = 60000);
// In-process control for the automatic boom collector (live_boom.cpp), each waiting up to `timeout_ms` (false on
// timeout): capture the held frame into `dir` (kAutoDraws: draws.txt of the frame drawn again traced; kAutoScreen:
// screen.png), release `n` frames and freeze again, thaw.
enum : u32 { kAutoDraws = 1u << 0, kAutoScreen = 1u << 4 };
bool Held();
bool AutoCapture(u32 what, const char* dir, u32 timeout_ms);
bool AutoStep(u32 n, u32 timeout_ms);
void AutoThaw();
// Presenter: current swapchain extent and letterboxed game area; the swapchain image just presented (kScreen).
void Geometry(u32 w, u32 h, s32 ax, s32 ay, u32 aw, u32 ah);
void Screen(u32 w, u32 h, u32 format, u32 texel, const u8* pixels, const Hdr::Output* hdr = nullptr);
} // namespace Gow3::LiveFrame
