// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include "orbis/common/types.h"

// GPU timestamps of every retired frame (GOW3_GPU_PROF, `gowscope gpu`): a live ring the tools read from outside the process,
// and spikes (frame GPU time against the median of the last 64) copied with the normal frames before them into a second,
// much larger ring.
// Exported as gow3_gpuprof_set(level, k, min_ms), which also switches the level live.
namespace Gow3::LiveGpuProf {
enum : u8 { kPass, kDraw, kDispatch, kResync, kFx };  // kFx: a OrbShdr hash (0 = resolve, 1 = depth reduction), x half resolution
enum : int { kFxNative = 3, kFxHalf = 4 };  // extra profiling levels for the particle benchmark
int ParticleMode();
// One begin/end timestamp pair.
//   pass:     a, b color 0 and depth base; n x m extent; x draws in it
//   draw:     a, b vs and ps address; n vertex/index count, m instances; x dynamic state groups it changed (bit per group,
//             Draw's PROF_CH order)
//   dispatch: a cs address; n, m, x groups
//   resync:   n mid-frame texture uploads, m lazy writes written back first (Submit, between blocks)
struct Rec {
    u64 a = 0, b = 0;
    u32 n = 0, m = 0;
    u32 order = 0;  // chain order: (block + 1) << 16 | item in the block, or the pair in serial recording
    u16 x = 0;
    u8 kind = kPass, samples = 0;
};
static_assert(sizeof(Rec) == 32);

// 0 off, 1 passes, dispatches and resyncs, 2 also every draw. Submit takes it once per frame.
int Level();
void SetLevel(int level);
// Retire thread, per retired frame: `ts` holds copy start, copy end, frame end, then `n` begin/end pairs (`ok` false: the
// query results were not all available and the frame only counts as lost).
void Publish(u64 frame, bool ok, const u64* ts, const Rec* recs, u32 n, double tick_ms, int level);
#ifdef GOW3_OFFLINE
inline void (*offline_sink)(const u64* ts, const Rec* recs, u32 n, double tick_ms);  // framecap replay: every published frame
#endif
} // namespace Gow3::LiveGpuProf
