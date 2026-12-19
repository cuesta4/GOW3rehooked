// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <chrono>
#include <cstdint>
#include <functional>
#include <span>
#include "orbis/common/types.h"

namespace Gpu {
struct Surface;
}

// The GPU thread: each submit is drawn by the Vulkan renderer (gpu/vk_gpu.cpp) and waited for, then its PM4 is
// walked in order for what the guest observes in memory (fences, labels, interrupts, memory writes and copies), so labels
// follow the GPU's work. GOW3_NULL_GPU=1 skips the drawing.
namespace Gow3 { struct Config; }
namespace Gow3::GpuThread {
// ---- Lifecycle and submission ----
void Configure(Config& config);
void Start();
// Command buffers as (address, dword count); processed asynchronously in submission order.
void Submit(std::span<const u32* const> buffers, std::span<const u32> dwords);
// FlipArenas (frame_hooks.cpp), right before 011F0F00 resets arenas: waits until the renderer has
// copied the memory of every submit the reset may reuse: all of them, or all but 1–2 while spare arenas rotate. The game
// submits a frame during the next one and checks the GPU's progress only mid-frame (label F−2), after its first updates
// already rewrote that arena; the real GPU has read it by then.
void AwaitCopies();
// Input latency: with frames finished ahead of their flips, the frame loop starts the next one only when one submit at most still
// waits for its flip (the reserve), or none while the frames take well under a frame's time, from the game to the GPU. Without
// the wait every stage fills up, each queued frame a whole frame of lag.
void AwaitQueue();
bool QueueLimited();  // it does: the frames finish ahead of their flips
bool SustainedReserve();  // the whole frame cost history required the reserve
void ExcludeFromCost(std::chrono::nanoseconds wait);  // a wait of the game main thread (Reflex), no work of the frame
u64 FlipSubmit();                      // the submit whose end-of-pipe interrupt the guest last got: the one it flips
u64 FlipWork();                        // PresentationQueue::Submit's `work` for that flip
void FlipTaken(u64 submit, bool early);  // its flip took effect; early: it had waited for its time
// Wakes any GPU thread WaitRegMem waiting on `address`.
void NotifyWaitRegMem(u64 address);
// The resting spare arena descriptors FlipArenas holds aside (up to 2 pairs: half, 1 MB), from the game's main thread.
void SetSpareArenas(u64 half0, u64 small0, u64 half1 = 0, u64 small1 = 0);

// ---- Display ----
// The image the renderer drew at a display buffer's guest address; callable from any thread.
bool DisplaySurface(u64 address, Gpu::Surface& out);
// Every renderer queue idle, each under its own lock (0 when there is no renderer); a VkResult. Any thread.
int WaitRendererIdle();

// ---- Video frame state ----
void TraceDecodedVideo(u64 address, u32 width, u32 height, u64 tag);
u64 VideoFrameVersion(u64 address);
void ResetVideoFrameVersions();
bool IsVideoOutput(u64 address, u64 size);
bool InTextureHeap(u64 lo, u64 hi);
bool CinematicActive();

// ---- Frame timing recorder & video/audio trace (debug/frame_recorder.cpp, debug/video_trace.cpp) ----
// Frame recorder (debug runs only; no-ops otherwise): each flip (vblank thread) and present (presentation thread); the file,
// when the window closes. A flip: the vblank thread's wake-up after its deadline, of which `stale_us` was already overdue
// when it planned the sleep (it was busy before), and the microseconds the previous pass spent completing the flip and
// on the vblank events.
void RecordFlip(s64 late_ns, u32 pending, u32 stale_us, u32 flip_us, u32 event_us);
void RecordPresent(std::chrono::steady_clock::time_point start, std::chrono::steady_clock::time_point acquired);
void WriteFrames();
void TraceVideoTexture(u64 address, u64 frame, u32 flags);
void TraceVideoCopy(u64 address, u64 frame, bool end);
bool VideoTraceEnabled();
u64 VideoTraceClock();
void TraceAudioQueue(u64 stream, u64 start, u64 schedule, u32 queued, u32 threshold, u32 buffer_size, u32 rate, u32 channels);
void TraceAudioFlow(u32 kind, u64 port, s64 value = 0);
void TraceVideoReadback(u64 address, u64 size, u64 frame, bool skipped);
} // namespace Gow3::GpuThread
