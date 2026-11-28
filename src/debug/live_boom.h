// SPDX-FileCopyrightText: Copyright 2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <atomic>
#include <utility>
#include <vector>
#include "orbis/common/types.h"

// Live vertex-explosion, bone-anomaly and CPU->GPU synchronization race detector for tools/gowscope.
// Exported via gow3_boom() / gow3_boom_config(). Outside enabled checks, hooks cost a relaxed atomic load.
namespace Gow3::LiveBoom {
enum : u32 {
    kEnabled     = 1u << 0,
    kCheckBones  = 1u << 1,  // Audit bone matrices (ValidBone, velocity palette divergence, root-relative jumps)
    kCheckStream = 1u << 2,  // Audit float vertex buffers (NaN/Inf/huge) in audited draws
    kRaceGuard   = 1u << 3,  // PAGE_READONLY on submitted arena interior pages + FlipBeforeCopy + hash diff + StaleRead
    kTrackAllocs = 1u << 4,  // Record 0x1aabe0 arena allocations into a lock-free ring for caller attribution
    kAutoFreeze  = 1u << 5,  // Call LiveFrame::TriggerFreeze() on incidents matching trigger_mask
    // Debug runs without a tool (on by default, GOW3_LIVE_BOOM=0 turns it off): every new finding freezes the game, the
    // frame (screen, draw trace) and the writers of its bytes are collected into the session's debug report, the game
    // goes on. A tool's `boom on` replaces it.
    kAutoCollect = 1u << 6,
};

inline std::atomic<u32> active{0};
inline std::atomic<u32> gpu_delay_us{0};
inline bool Wanted(u32 what) {
    const u32 f = active.load(std::memory_order_relaxed);
    return (f & (kEnabled | what)) == (kEnabled | what);
}

void Install(uintptr_t guest_base);
void Shutdown();

void RecordAlloc(u64 addr, u32 size, u32 caller_va, u64 arena_desc);
void BeforeArenaReset(u64 arena0, u64 arena1);

void BeforeSubmit(u64 submit_id,
                  const std::vector<std::pair<const u32*, u32>>& buffers,
                  const std::vector<std::pair<u64, u64>>& guard_arenas,
                  const std::vector<std::pair<u64, u64>>& resting_arenas,
                  const std::vector<std::pair<u64, u64>>& other_half_arenas,
                  const std::vector<std::pair<u64, u64>>& regions);
void AfterStage(u64 submit_id);
// The renderer's reads of frame `submit_id` (its tracker: every guest range the frame's GPU work reads: textures,
// index, vertex and constant buffers, descriptor tables), so incidents know whether the GPU reads what changed.
void BeginGpuFrame(u64 submit_id);  // 0: not recorded (replays, guards off)
void NoteGpuRead(u64 lo, u64 hi);   // any recording thread
} // namespace Gow3::LiveBoom
