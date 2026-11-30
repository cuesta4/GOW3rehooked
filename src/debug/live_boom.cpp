// SPDX-License-Identifier: GPL-2.0-or-later
#include "debug/live_boom.h"
#include "debug/debug.h"
#include "debug/dump_archive.h"
#include "debug/live_debug.h"
#include "orbis/common/util.h"
#include "orbis/core/linker.h"
#include "orbis/core/module.h"
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <mutex>
#include <thread>
#include "debug/live_frame.h"
#include "gpu/buffers.h"
#include "gpu/piece_hash.h"
#include "main/host.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <format>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#endif

namespace Gow3::LiveBoom {
namespace {

enum BoomReason : u32 {
    kBoomBadBone         = 1u << 0,
    kBoomVelocitySplit   = 1u << 1,
    kBoomBoneJump        = 1u << 2,
    kBoomBadVertex       = 1u << 3,
    kBoomGuardFault      = 1u << 4,
    kBoomPostSubmitWrite = 1u << 5,
    kBoomFlipBeforeCopy  = 1u << 6,
    kBoomStaleRead       = 1u << 7,
};

enum ConfigOp : u32 {
    kOpApply        = 1u << 0,
    kOpClearRing    = 1u << 1,
    kOpResetIgnores = 1u << 2,
};

constexpr u32 kRingCap = 256;
constexpr u32 kAllocCap = 65536;
constexpr u32 kMaxGuards = 32;
constexpr u64 kPageSize = 0x1000;
constexpr u64 kEbootCodeSpan = 0x1000000;  // VA 0x01000000..0x02000000

struct Config {
    u32 flags = 0;
    u32 trigger_mask = 0xFFu;
    u32 gpu_delay_us = 0;
    u32 freeze_timeout_ms = 60000;
    float bone_len_min2 = -1.f;  // squared axis length floor; negative: none (models hide parts at scale 0, flatten decals)
    float bone_len_max2 = 1e4f;
    float bone_pos_limit = 1e5f;
    float jump_threshold = 100.0f;  // weapon bones (Kratos 74..76) swing ~21 units a frame; explosions go far beyond
    float root_match_dist = 15.0f;
    float velocity_split_dist = 50.0f;
    float vertex_abs_limit = 1e6f;
    u32 max_draws_audit = 4096;
    u64 focus_vs = 0;
    u32 ignore_reasons = 0;
    u32 ignore_vs_count = 0;
    u64 ignore_vs[4]{};
    u32 ignore_callers[4]{};
    u32 ignore_caller_count = 0;
    u32 pad0 = 0;
    u32 reserved[10]{};
};
static_assert(sizeof(Config) == 160);

struct Incident {
    u64 seq = 0;
    u64 frame = 0;
    u64 timestamp_ns = 0;
    u32 reason = 0;
    u32 draw_idx = ~0u;
    u64 vs_addr = 0;
    u64 addr = 0;
    u64 end_addr = 0;
    u64 rip_va = 0;
    u32 thread_id = 0;
    u32 elem_idx = 0;
    u32 aux0 = 0;
    u32 aux1 = 0;
    float val0 = 0.0f;
    float val1 = 0.0f;
    u32 alloc_caller_va = 0;
    u32 alloc_size = 0;
    u64 alloc_addr = 0;
    u32 stack_count = 0;
    u32 frozen = 0;
    u32 stack_va[8]{};
    u32 dwords[16]{};
    char note[96]{};
    // The smallest GPU range over the bytes (renderer tracker) and, looked up when the incident is judged (the arena is
    // reused frames later), the allocation that range starts in: a range running past its allocation's end covers the
    // next allocation without being that data.
    u64 gpu_lo = 0;
    u32 gpu_size = 0;
    u32 gpu_owner_caller = 0;
    u64 gpu_owner_base = 0;
    u32 gpu_owner_size = 0;
    u32 pad2 = 0;
};
static_assert(sizeof(Incident) == 336);

struct Info {
    Config* cfg = nullptr;
    const Incident* ring = nullptr;
    u32 version = 2;
    u32 ring_cap = kRingCap;
    u32 incident_size = sizeof(Incident);
    u32 config_size = sizeof(Config);
    std::atomic<u64> seq{0};
    std::atomic<u64> total_detected{0};
    std::atomic<u64> audits_run{0};
    std::atomic<u64> allocs_recorded{0};
    std::atomic<u64> guard_faults{0};
    std::atomic<u32> armed_guards{0};
    u32 pad = 0;
    u64 eboot_base = 0;
    // version 2: the allocation ring (AllocRec[alloc_cap]), for the tool to name the block an address belongs to
    const void* allocs = nullptr;
    u64 alloc_cap = 0;
};
static_assert(sizeof(Info) == 104);

struct AllocRec {
    std::atomic<u64> seq{0};
    u64 addr = 0;
    u64 desc = 0;
    u32 size = 0;
    u32 caller_va = 0;
    u32 thread = 0;
    u32 pad = 0;
};
static_assert(sizeof(AllocRec) == 40);  // read by tools/gowscope (boomFindAlloc)

struct GuardSlot {
    u64 submit_id = 0;
    u64 lo = 0;
    u64 hi = 0;
    u64 p0 = 0;
    u64 p1 = 0;
    u64 pre_hash = 0;
    u32 old_prot = 0;
    bool active = false;
    bool ro_armed = false;
    bool faulted = false;
};

struct StagedSnap {
    u64 lo = 0;
    u64 hi = 0;
    u64 hash = 0;
    u64 frame = 0;
};
constexpr u32 kMaxStagedSnaps = 8;

struct PoseEntry {
    u64 frame = 0;
    std::array<float, 3> anchor{};
    std::vector<std::array<float, 3>> pos;
};

struct RecentGuard {
    u64 p0 = 0;
    u64 p1 = 0;
};
constexpr u32 kRecentGuards = 64;

class SpinLock {
    std::atomic_flag flag = ATOMIC_FLAG_INIT;
public:
    void lock() noexcept {
        while (flag.test_and_set(std::memory_order_acquire)) {
            while (flag.test(std::memory_order_relaxed)) {}
        }
    }
    void unlock() noexcept { flag.clear(std::memory_order_release); }
};
struct SpinGuard {
    SpinLock& s;
    explicit SpinGuard(SpinLock& l) noexcept : s(l) { s.lock(); }
    ~SpinGuard() { s.unlock(); }
};

Config cfg{};
Incident ring[kRingCap]{};
AllocRec alloc_ring[kAllocCap]{};
std::atomic<u64> alloc_head{0};
GuardSlot guard_slots[kMaxGuards]{};
// post-write diagnosis: each guard's bytes at Submit, and the guest ranges the audited draws of the last frames read.
std::vector<u8> guard_snaps[kMaxGuards];
constexpr u64 kMaxGuardSnap = 16ull << 20;
struct DrawRead {
    u64 lo, hi, vs;
    u32 draw;
};
constexpr u32 kReadFrames = 8;
std::vector<DrawRead> draw_reads[kReadFrames];
u64 draw_reads_frame[kReadFrames]{};
// The renderer's reads of each recent frame (tracker), and their sorted, merged form for queries (GPU thread).
std::atomic<u64> gpu_frame{0};
std::vector<std::pair<u64, u64>> gpu_reads[kReadFrames], gpu_sorted[kReadFrames];
u64 gpu_reads_frame[kReadFrames]{}, gpu_sorted_frame[kReadFrames]{};
// Incidents whose readers are known only once their frame is staged: guard faults (raised mid-frame) and the
// previous half's stale bytes (read by the frame being recorded).
constexpr u32 kMaxPendingFaults = 64;
StagedSnap staged_snaps[kMaxStagedSnaps]{};
std::vector<u8> staged_bytes[kMaxStagedSnaps];  // each staged snapshot's bytes as staged (stale-read diff)
RecentGuard recent_guards[kRecentGuards]{};
u32 recent_guard_head = 0;
std::atomic<bool> ever_armed_guard{false};
SpinLock guard_lock;
SpinLock emit_lock;
std::atomic<u32> active_guard_slots{0};
uintptr_t g_guest_base = 0;
#ifdef _WIN32
void* veh_handle = nullptr;
#endif
std::atomic<bool> reset_poses{false};

Info info{
    .cfg = &cfg,
    .ring = ring,
};

// Game-thread only state (BeforeSubmit).
u32 sh_regs[0x400]{};
std::unordered_map<u32, std::vector<PoseEntry>> pose_history;
std::vector<std::pair<u32, PoseEntry>> pose_pending;
std::unordered_set<u64> seen_palettes;
std::unordered_set<u64> seen_streams;
std::unordered_set<u64> seen_vel_palettes;
std::unordered_set<u64> seen_jump_palettes;
std::vector<std::pair<u64, u64>> sorted_resting;
std::vector<std::pair<u64, u64>> sorted_regions;

u64 NowNs() noexcept {
    return u64(std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
}

u64 ToEbootVa(uintptr_t p) noexcept {
    if (g_guest_base && p >= g_guest_base && p < g_guest_base + kEbootCodeSpan)
        return u64(u32(p - g_guest_base + 0x1000000));
    return u64(p);
}

void CopyNote(Incident& inc, const char* s) noexcept {
    if (!s) return;
    const size_t n = strnlen(s, sizeof(inc.note) - 1);
    std::memcpy(inc.note, s, n);
    inc.note[n] = '\0';
}

bool FindAlloc(u64 addr, u32& out_caller, u32& out_size, u64& out_base) noexcept {
    if (!addr) return false;
    const u64 head = alloc_head.load(std::memory_order_acquire);
    const u64 count = std::min<u64>(head, kAllocCap);
    for (u64 i = 0; i < count; ++i) {
        const u64 idx = head - 1 - i;
        const AllocRec& rec = alloc_ring[idx & (kAllocCap - 1)];
        const u64 s1 = rec.seq.load(std::memory_order_acquire);
        if (s1 != idx + 1) continue;
        const u64 base = rec.addr;
        const u32 sz = rec.size;
        const u32 caller = rec.caller_va;
        const u64 s2 = rec.seq.load(std::memory_order_acquire);
        if (s1 == s2 && addr >= base && addr < base + sz) {
            out_caller = caller;
            out_size = sz;
            out_base = base;
            return true;
        }
    }
    return false;
}

bool IsIgnored(u32 reason, u64 vs_addr, u32 caller_va) noexcept {
    if (cfg.ignore_reasons & reason) return true;
    if (vs_addr) {
        const u32 nv = std::min<u32>(cfg.ignore_vs_count, 4u);
        for (u32 i = 0; i < nv; ++i)
            if (cfg.ignore_vs[i] && cfg.ignore_vs[i] == vs_addr) return true;
    }
    if (caller_va) {
        const u32 nc = std::min<u32>(cfg.ignore_caller_count, 4u);
        for (u32 i = 0; i < nc; ++i)
            if (cfg.ignore_callers[i] && cfg.ignore_callers[i] == caller_va) return true;
    }
    return false;
}

// Incident::elem_idx for the diagnosed reasons: the low byte holds flags (PostWriteFlags for a diff; kDiag says a diff
// or a reader count is present), bits 8..15 the page protection at the copy, bits 16..31 the audited draw reads that
// overlap the changed or written bytes.
enum DiagFlags : u32 {
    kPwGuarded = 1,      // bytes changed inside the pages the guard made read-only
    kPwEdge = 2,         // bytes changed in the partial first/last page, which no guard covers
    kPwGuardLost = 4,    // the guard's pages were no longer read-only at the copy: something else changed their protection
    kPwRead = 8,         // an audited draw of that frame reads changed bytes
    kPwNoSnapshot = 16,  // range too large to copy: only the hashes differ
    kPwNoGuard = 32,     // the guard was never armed (no whole page, or VirtualProtect failed)
    kDiag = 128,         // the diff / reader count below is present
};

// Changed runs of `size` bytes at `lo` (gaps under 16 bytes merged): byte count, first/last offset, every run.
struct Diff {
    u64 changed = 0, first = ~0ull, last = 0;
    std::vector<std::pair<u64, u64>> runs;  // [lo, hi) offsets
};
Diff DiffBytes(const u8* pre, const u8* now, u64 size) {
    Diff d;
    u64 run_lo = 0, run_hi = 0;
    bool open = false;
    for (u64 o = 0; o < size; o += 8) {
        const u64 n = std::min<u64>(8, size - o);
        if (!std::memcmp(pre + o, now + o, n)) continue;
        u64 a = o, b = o + n;
        while (a < b && pre[a] == now[a]) ++a;
        while (b > a && pre[b - 1] == now[b - 1]) --b;
        for (u64 i = a; i < b; ++i) d.changed += pre[i] != now[i];
        d.first = std::min(d.first, a), d.last = std::max(d.last, b);
        if (open && a <= run_hi + 16) {
            run_hi = b;
        } else {
            if (open) d.runs.push_back({run_lo, run_hi});
            run_lo = a, run_hi = b, open = true;
        }
    }
    if (open) d.runs.push_back({run_lo, run_hi});
    return d;
}
// Audited draw reads of frame `frame` overlapping any of `runs` (offsets from `lo`): count and the first one.
struct Readers {
    u32 count = 0, draw = ~0u;
    u64 vs = 0;
    bool known = false;      // that frame's audited draw reads are still kept
    bool gpu_known = false;  // the renderer's reads of that frame are recorded (every range its GPU work reads)
    bool gpu = false;        // and one of them overlaps
    u64 gpu_lo = 0, gpu_hi = 0;  // the smallest overlapping range the renderer declared
};
SpinLock gpu_reads_lock;
// The merged GPU reads of `frame`, or null when they are not (or no longer) recorded. GPU thread only.
const std::vector<std::pair<u64, u64>>* GpuReadsOf(u64 frame) {
    if (!frame) return nullptr;
    const u32 slot = u32(frame % kReadFrames);
    if (gpu_sorted_frame[slot] != frame) {
        {
            SpinGuard lk(gpu_reads_lock);
            if (gpu_reads_frame[slot] != frame) return nullptr;
            gpu_sorted[slot] = gpu_reads[slot];
        }
        std::sort(gpu_sorted[slot].begin(), gpu_sorted[slot].end());
        gpu_sorted[slot].erase(std::unique(gpu_sorted[slot].begin(), gpu_sorted[slot].end()), gpu_sorted[slot].end());
        gpu_sorted_frame[slot] = frame;
    }
    return &gpu_sorted[slot];
}
// The smallest declared range (sorted by start, unmerged) overlapping [lo, hi), into [best_lo, best_hi).
void SmallestOverlap(const std::vector<std::pair<u64, u64>>& sorted, u64 lo, u64 hi, u64& best_lo, u64& best_hi) {
    const auto end = std::lower_bound(sorted.begin(), sorted.end(), std::pair<u64, u64>{hi, 0});
    for (auto it = sorted.begin(); it != end; ++it)
        if (it->second > lo && (best_hi == best_lo || it->second - it->first < best_hi - best_lo)) best_lo = it->first, best_hi = it->second;
}
Readers ReadersOf(u64 frame, u64 lo, const std::vector<std::pair<u64, u64>>& runs, bool with_gpu = true) {
    Readers r;
    if (with_gpu)
        if (const auto* g = GpuReadsOf(frame)) {
            r.gpu_known = true;
            for (const auto& [a, b] : runs) SmallestOverlap(*g, lo + a, lo + b, r.gpu_lo, r.gpu_hi);
            r.gpu = r.gpu_hi > r.gpu_lo;
        }
    const u32 slot = u32(frame % kReadFrames);
    if (draw_reads_frame[slot] != frame) return r;
    r.known = true;
    for (const DrawRead& d : draw_reads[slot])
        for (const auto& [a, b] : runs)
            if (d.lo < lo + b && lo + a < d.hi) {
                if (!r.count++) r.draw = d.draw, r.vs = d.vs;
                break;
            }
    return r;
}
// Incident::elem_idx bits 30/31: the GPU reads of the frame are known / overlap the bytes; 16..29: audited draw reads.
constexpr u32 kGpuKnown = 1u << 30, kGpuRead = 1u << 31;
void PutGpuOwner(Incident& inc, const Readers& rd) {
    if (!rd.gpu) return;
    inc.gpu_lo = rd.gpu_lo, inc.gpu_size = u32(std::min<u64>(rd.gpu_hi - rd.gpu_lo, 0xFFFFFFFFu));
    u32 caller = 0, size = 0;
    u64 base = 0;
    if (Wanted(kTrackAllocs) && FindAlloc(rd.gpu_lo, caller, size, base))
        inc.gpu_owner_caller = caller, inc.gpu_owner_size = size, inc.gpu_owner_base = base;
}
u32 ReaderBits(const Readers& rd) {
    return std::min<u32>(rd.count, 0x3FFF) << 16 | (rd.gpu_known ? kGpuKnown : 0) | (rd.gpu ? kGpuRead : 0);
}
// A diff into the incident: changed bytes and runs, up to 4 runs as {offset from lo, length} in stack_va, 32 bytes
// before/after from the first change in dwords, readers; `guarded` from the guard's read-only pages [p0, p1).
void PutDiff(Incident& inc, u64 lo, const u8* pre, const u8* now, u64 size, const Diff& d, const Readers& rd, u64 p0, u64 p1,
             u32 flags) {
    u64 guarded = 0;
    for (const auto& [a, b] : d.runs) {
        const u64 g0 = std::max(lo + a, p0), g1 = std::min(lo + b, p1);
        if (g1 > g0) guarded += g1 - g0;
    }
    guarded = std::min(guarded, d.changed);
    flags |= kDiag | (guarded ? kPwGuarded : 0) | (d.changed > guarded ? kPwEdge : 0) | (rd.count || rd.gpu ? kPwRead : 0);
    inc.addr = lo + (d.first == ~0ull ? 0 : d.first);
    inc.end_addr = lo + d.last;
    inc.aux0 = u32(std::min<u64>(d.changed, 0xFFFFFFFFu));
    inc.aux1 = u32(std::min<u64>(d.runs.size(), 0xFFFFFFFFu));
    inc.elem_idx = (inc.elem_idx & 0xFF00u) | flags | ReaderBits(rd);
    inc.val0 = float(guarded);
    inc.val1 = float(d.changed - guarded);
    inc.draw_idx = rd.draw;
    inc.vs_addr = rd.vs;
    const u32 nr = u32(std::min<size_t>(d.runs.size(), 4));
    for (u32 r = 0; r < nr; ++r)
        inc.stack_va[2 * r] = u32(d.runs[r].first), inc.stack_va[2 * r + 1] = u32(d.runs[r].second - d.runs[r].first);
    inc.stack_count = nr * 2;
    if (pre && d.first != ~0ull) {
        const u64 o = std::min<u64>(d.first & ~3ull, size >= 32 ? size - 32 : 0), n = std::min<u64>(32, size - o);
        std::memcpy(inc.dwords, pre + o, n);
        std::memcpy(inc.dwords + 8, now + o, n);
    }
}

// ---- Automatic collection (debug runs without a tool) ----------------------------------------------------------------
// A finding is the reason with what names its source: the block's allocator (and whether the GPU reads it) for arena
// incidents, the writing instruction for guard faults, the shader and bone for bones. Each new one (at most one every
// 2 s, 16 a session) freezes the game; a collector thread then captures the frame (screen, draw trace), watches the
// changed bytes for their writers while the game runs 4 frames, thaws it and stores it all in the session's debug
// report under boom/; boom/summary.txt counts every incident by finding.
struct Finding {
    u32 reason = 0, count = 0;
    u64 first = 0, last = 0, seq = 0;
    bool collected = false;
    char note[96]{};
};
std::mutex auto_mutex;
std::condition_variable_any auto_cv;
std::deque<Incident> auto_jobs;
std::unordered_map<u64, Finding> findings;
std::chrono::steady_clock::time_point last_collection{};
u32 collections = 0;
constexpr u32 kMaxCollections = 16;

u64 FindingKey(const Incident& inc) {
    u64 k = inc.reason;
    const auto mix = [&](u64 v) { k = (k ^ v) * 0x100000001B3ull; };
    if (inc.reason & kBoomBadVertex) mix(inc.vs_addr);  // one finding per shader (vertex counts differ draw to draw)
    else if (inc.reason & (kBoomBadBone | kBoomBoneJump | kBoomVelocitySplit)) mix(inc.vs_addr), mix(inc.aux0), mix(inc.elem_idx);
    else mix(inc.alloc_caller_va), mix(inc.reason == kBoomGuardFault ? inc.rip_va : 0), mix((inc.elem_idx >> 31) & 1);
    return k;
}
// Counts the incident under its finding; true when it is new and a collection may run now.
bool NoteFinding(const Incident& inc) {
    std::scoped_lock lock(auto_mutex);
    Finding& f = findings[FindingKey(inc)];
    if (!f.count++) f.reason = inc.reason, f.first = inc.frame, std::memcpy(f.note, inc.note, sizeof(f.note));
    f.last = inc.frame;
    if ((inc.reason & (kBoomGuardFault | kBoomPostSubmitWrite | kBoomStaleRead)) &&
        (inc.elem_idx & kGpuKnown) && !(inc.elem_idx & kGpuRead))
        return false;
    const auto now = std::chrono::steady_clock::now();
    if (f.collected || collections >= kMaxCollections || !(cfg.trigger_mask & inc.reason) ||
        (collections && now - last_collection < std::chrono::seconds(2)))
        return false;
    f.collected = true, last_collection = now, ++collections;
    return true;
}
void QueueCollection(const Incident& inc) {
    {
        std::scoped_lock lock(auto_mutex);
        findings[FindingKey(inc)].seq = inc.seq;
        auto_jobs.push_back(inc);
    }
    auto_cv.notify_one();
}

bool EmitIncident(Incident& inc) noexcept {
    inc.timestamp_ns = NowNs();
    if (!inc.thread_id) inc.thread_id = ThreadId();
    if (!inc.alloc_caller_va && inc.addr && Wanted(kTrackAllocs))
        FindAlloc(inc.addr, inc.alloc_caller_va, inc.alloc_size, inc.alloc_addr);
    if (IsIgnored(inc.reason, inc.vs_addr, inc.alloc_caller_va)) return false;

    // One shot: the first matching incident freezes and disarms the freeze (recording goes on, a thaw sticks);
    // boom on / watch --rearm arm it again.
    const bool automatic = active.load(std::memory_order_relaxed) & kAutoCollect;
    const bool do_freeze = automatic ? NoteFinding(inc)
                                     : (cfg.trigger_mask & inc.reason) && (active.fetch_and(~u32(kAutoFreeze), std::memory_order_acq_rel) & kAutoFreeze);
    if (do_freeze) inc.frozen = 1;

    {
        SpinGuard lk(emit_lock);
        const u64 s = info.seq.load(std::memory_order_relaxed) + 1;
        inc.seq = s;
        ring[(s - 1) & (kRingCap - 1)] = inc;
        info.total_detected.fetch_add(1, std::memory_order_relaxed);
        info.seq.store(s, std::memory_order_release);
    }

    if (do_freeze) LiveFrame::TriggerFreeze(cfg.freeze_timeout_ms);
    if (do_freeze && automatic) QueueCollection(inc);
    return true;
}

#ifdef _WIN32
void UnprotectRange(u64 p0, u64 p1, u32 old_prot) noexcept {
    if (p1 <= p0) return;
    DWORD unused = 0;
    VirtualProtect(reinterpret_cast<void*>(p0), SIZE_T(p1 - p0), old_prot ? old_prot : PAGE_READWRITE, &unused);
}
#else
void UnprotectRange(u64, u64, u32) noexcept {}
#endif

void DisarmAllGuards() noexcept {
    SpinGuard lk(guard_lock);
    for (GuardSlot& s : guard_slots) {
        if (s.ro_armed) {
            UnprotectRange(s.p0, s.p1, s.old_prot);
            s.ro_armed = false;
        }
        s.active = false;
    }
    std::memset(staged_snaps, 0, sizeof(staged_snaps));
    info.armed_guards.store(0, std::memory_order_release);
    active_guard_slots.store(0, std::memory_order_release);
}

struct StaleHalf {
    Incident inc;
    std::vector<u8> pre;
    Diff d;
    u64 lo, size;
};
std::vector<StaleHalf> pending_stale;
Incident pending_faults[kMaxPendingFaults]{};
u32 n_pending_faults = 0;
SpinLock pending_lock;

#ifdef _WIN32
LONG CALLBACK OnGuardFault(PEXCEPTION_POINTERS ex) {
    if (!ex || !ex->ExceptionRecord || !ex->ContextRecord) return EXCEPTION_CONTINUE_SEARCH;
    if (ex->ExceptionRecord->ExceptionCode != EXCEPTION_ACCESS_VIOLATION) return EXCEPTION_CONTINUE_SEARCH;
    if (ex->ExceptionRecord->NumberParameters < 2 || ex->ExceptionRecord->ExceptionInformation[0] != 1)
        return EXCEPTION_CONTINUE_SEARCH;
    if (!ever_armed_guard.load(std::memory_order_relaxed)) return EXCEPTION_CONTINUE_SEARCH;

    const u64 fault_addr = u64(ex->ExceptionRecord->ExceptionInformation[1]);
    GuardSlot hit{};
    bool matched = false;
    bool in_recent = false;
    {
        SpinGuard lk(guard_lock);
        for (GuardSlot& s : guard_slots) {
            if (!s.ro_armed || fault_addr < s.p0 || fault_addr >= s.p1) continue;
            UnprotectRange(s.p0, s.p1, s.old_prot);
            s.ro_armed = false;
            info.armed_guards.fetch_sub(1, std::memory_order_acq_rel);
            const bool first = !s.faulted;
            s.faulted = true;
            if (!first) return EXCEPTION_CONTINUE_EXECUTION;
            hit = s;
            matched = true;
            break;
        }
        if (!matched) {
            for (const RecentGuard& rg : recent_guards) {
                if (rg.p1 > rg.p0 && fault_addr >= rg.p0 && fault_addr < rg.p1) {
                    in_recent = true;
                    break;
                }
            }
        }
    }
    if (!matched) {
        if (!in_recent) return EXCEPTION_CONTINUE_SEARCH;
        MEMORY_BASIC_INFORMATION mi{};
        if (VirtualQuery(reinterpret_cast<const void*>(fault_addr), &mi, sizeof(mi)) &&
            (mi.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_WRITECOPY)))
            return EXCEPTION_CONTINUE_EXECUTION;
        return EXCEPTION_CONTINUE_SEARCH;
    }

    info.guard_faults.fetch_add(1, std::memory_order_relaxed);
    Incident inc{};
    inc.frame = hit.submit_id;
    inc.reason = kBoomGuardFault;
    inc.addr = fault_addr;
    inc.end_addr = hit.hi;
    inc.rip_va = ToEbootVa(uintptr_t(ex->ContextRecord->Rip));
    inc.aux0 = u32(fault_addr - hit.lo);

    // Scan current committed stack page for EBOOT code return pointers without risking recursive faults.
    const u64 rsp = u64(ex->ContextRecord->Rsp);
    const u64 page_end = (rsp & ~(kPageSize - 1)) + kPageSize;
    const u64 scan_end = std::min(page_end, (rsp & ~7ull) + 1024);
    for (u64 sp = rsp & ~7ull; sp + 8 <= scan_end && inc.stack_count < 8; sp += 8) {
        u64 v = 0;
        std::memcpy(&v, reinterpret_cast<const void*>(sp), 8);
        if (g_guest_base && v >= g_guest_base && v < g_guest_base + kEbootCodeSpan)
            inc.stack_va[inc.stack_count++] = u32(v - g_guest_base + 0x1000000);
    }

    const u64 snap = (fault_addr & ~3ull) >= hit.lo ? std::min<u64>(fault_addr & ~3ull, hit.hi > 64 ? hit.hi - 64 : hit.lo) : hit.lo;
    if (snap + 64 <= hit.hi && GuestMemory::Readable(snap, 64))
        std::memcpy(inc.dwords, reinterpret_cast<const void*>(snap), 64);
    std::snprintf(inc.note, sizeof(inc.note), "cpu write into submitted arena +0x%x @ rip %llx",
                  inc.aux0, static_cast<unsigned long long>(inc.rip_va));
    {  // emitted when its frame is staged, with who reads the block (AfterStage); nothing allocates here
        SpinGuard lk(pending_lock);
        if (n_pending_faults < kMaxPendingFaults) pending_faults[n_pending_faults++] = inc;
    }
    return EXCEPTION_CONTINUE_EXECUTION;
}
#endif

bool ValidBone(const float* f, u32* bad_col_out = nullptr, float* metric_out = nullptr) noexcept {
    for (u32 q = 0; q < 16; ++q) {
        if (!std::isfinite(f[q])) {
            if (bad_col_out) *bad_col_out = q;
            if (metric_out) *metric_out = f[q];
            return false;
        }
    }
    const float min2 = cfg.bone_len_min2, max2 = cfg.bone_len_max2, pos_lim = cfg.bone_pos_limit;
    for (u32 row = 0; row < 3; ++row) {
        const float len2 = f[row * 4] * f[row * 4] + f[row * 4 + 1] * f[row * 4 + 1] + f[row * 4 + 2] * f[row * 4 + 2];
        if (!(len2 > min2 && len2 < max2)) {
            if (bad_col_out) *bad_col_out = row;
            if (metric_out) *metric_out = len2;
            return false;
        }
    }
    const float max_pos = std::max({std::fabs(f[12]), std::fabs(f[13]), std::fabs(f[14])});
    if (!(max_pos < pos_lim)) {
        if (bad_col_out) *bad_col_out = 12;
        if (metric_out) *metric_out = max_pos;
        return false;
    }
    return true;
}

bool RangeIntersects(const std::vector<std::pair<u64, u64>>& ranges, u64 lo, u64 hi) noexcept {
    for (const auto& [rlo, rhi] : ranges)
        if (rlo < hi && lo < rhi) return true;
    return false;
}

void BuildRegionLists(const std::vector<std::pair<u64, u64>>& resting_arenas,
                      const std::vector<std::pair<u64, u64>>& regions) {
    sorted_resting.clear();
    sorted_resting.reserve(resting_arenas.size());
    for (const auto& r : resting_arenas) if (r.second > r.first) sorted_resting.push_back(r);

    sorted_regions.clear();
    sorted_regions.reserve(regions.size());
    for (const auto& r : regions) if (r.second > r.first) sorted_regions.push_back(r);
}

void CheckStaleRange(u64 submit_id, u32 draw_idx, u64 vs_addr, u64 addr, u64 bytes, u32 reg_slot, u32& frame_emits) {
    if (addr >= 0x10000 && bytes && draw_reads_frame[submit_id % kReadFrames] == submit_id)
        draw_reads[submit_id % kReadFrames].push_back({addr, addr + bytes, vs_addr, draw_idx});
    if (frame_emits >= 16 || addr < 0x10000 || !bytes) return;
    const bool readable = GuestMemory::Readable(addr, bytes);
    const char kind = GuestMemory::PageKind(addr);
    const bool in_resting = RangeIntersects(sorted_resting, addr, addr + bytes);
    if (!readable || kind == '?' || in_resting) {
        Incident inc{};
        inc.frame = submit_id;
        inc.reason = kBoomStaleRead;
        inc.draw_idx = draw_idx;
        inc.vs_addr = vs_addr;
        inc.addr = addr;
        inc.end_addr = addr + bytes;
        inc.elem_idx = reg_slot;
        inc.aux0 = u32(std::min<u64>(bytes, 0xFFFFFFFFu));
        inc.aux1 = u32(kind);
        CopyNote(inc, !readable ? "unreadable draw buffer" :
                      kind == '?' ? "address outside 32GB GPU mirror" :
                                    "draw reads resting spare arena");
        if (EmitIncident(inc)) ++frame_emits;
    }
}

std::array<float, 3> ComputeAnchor(const std::vector<std::array<float, 3>>& pos) noexcept {
    if (pos.empty()) return {};
    if (pos.size() < 3) return pos[0];
    const size_t n = std::min<size_t>(pos.size(), 512);
    float buf[512]{};
    std::array<float, 3> out{};
    for (u32 ax = 0; ax < 3; ++ax) {
        for (size_t i = 0; i < n; ++i) buf[i] = pos[i][ax];
        std::nth_element(buf, buf + n / 2, buf + n);
        out[ax] = buf[n / 2];
    }
    return out;
}

void AuditDraw(u64 submit_id, u32 draw_idx, u32 n_verts, u32 flags, u32& frame_emits) {
    const u64 vs_addr = (u64(sh_regs[0x48]) | u64(sh_regs[0x49]) << 32) << 8;
    if (!vs_addr) return;
    if (cfg.focus_vs && vs_addr != cfg.focus_vs) return;
    const u32* user = &sh_regs[0x4C];

    if (flags & kRaceGuard) {
        for (u32 i = 0; i < 4; i += 2) {
            const u64 p = u64(user[i]) | (u64(user[i + 1]) << 32);
            if (p >= 0x10000 && !(p & 3) && RangeIntersects(sorted_regions, p, p + 16))
                CheckStaleRange(submit_id, draw_idx, vs_addr, p, 16, i, frame_emits);
        }
    }

    const float* pal[2]{};
    u32 count[2]{}, regs[2]{};
    u64 bases[2]{};
    u32 n_pal = 0;

    for (u32 g = 0; g < 16; g += 4) {
        const u32 stride = (user[g + 1] >> 16) & 0x3FFF;
        const u32 raw_n = user[g + 2];
        const u64 base = u64(user[g]) | (u64(user[g + 1] & 0xFFFF) << 32);
        if (base < 0x10000 || (base & 3) || stride == 0 || raw_n == 0) continue;

        if (stride == 0x40 && g >= 4 && raw_n >= 2 && raw_n <= 512 && n_pal < 2) {
            const u64 bytes = u64(raw_n) * 0x40ull;
            if (flags & kRaceGuard) CheckStaleRange(submit_id, draw_idx, vs_addr, base, bytes, g, frame_emits);
            if (!GuestMemory::Readable(base, bytes)) continue;
            const u32 k = n_pal++;
            pal[k] = reinterpret_cast<const float*>(base);
            count[k] = raw_n;
            regs[k] = g;
            bases[k] = base;
            continue;
        }

        if ((flags & kCheckStream) && stride >= 12 && stride <= 256 && raw_n >= 3 && raw_n <= 65536) {
            const u32 df = (user[g + 3] >> 15) & 0xF;
            const u32 nfmt = (user[g + 3] >> 12) & 7;
            const u32 comps = df == 4 ? 1 : df == 11 ? 2 : df == 13 ? 3 : df == 14 ? 4 : 0;
            if (nfmt != 7 || !comps || stride < comps * 4) continue;
            if (stride == 0x10 && df == 14) continue;  // GNM constant buffer (vec4 uniforms: ints, masks, colors, 0xFEFEFEFE fill)
            const u64 bytes = u64(raw_n) * stride;
            if (flags & kRaceGuard) CheckStaleRange(submit_id, draw_idx, vs_addr, base, bytes, g, frame_emits);
            if (!RangeIntersects(sorted_regions, base, base + bytes)) continue;
            if (!GuestMemory::Readable(base, bytes)) continue;
            const u64 skey = base ^ (u64(raw_n) << 40) ^ (u64(stride) << 28);
            if (!seen_streams.insert(skey).second) continue;

            const auto* vb = reinterpret_cast<const u8*>(base);
            const float limit = cfg.vertex_abs_limit;
            for (u32 vi = 0; vi < raw_n; ++vi) {
                float f[4]{};
                std::memcpy(f, vb + u64(vi) * stride, comps * 4);
                bool bad = false;
                float bad_val = 0.0f;
                for (u32 c = 0; c < comps; ++c) {
                    if (!std::isfinite(f[c]) || !(std::fabs(f[c]) < limit)) {
                        bad = true;
                        bad_val = f[c];
                        break;
                    }
                }
                if (bad && frame_emits < 16) {
                    Incident inc{};
                    inc.frame = submit_id;
                    inc.reason = kBoomBadVertex;
                    inc.draw_idx = draw_idx;
                    inc.vs_addr = vs_addr;
                    inc.addr = base + u64(vi) * stride;
                    inc.end_addr = base + bytes;
                    inc.elem_idx = vi;
                    inc.aux0 = raw_n;
                    inc.aux1 = stride;
                    inc.val0 = bad_val;
                    std::memcpy(inc.dwords, vb + u64(vi) * stride, std::min<size_t>(sizeof(inc.dwords), stride));
                    std::snprintf(inc.note, sizeof(inc.note), "bad float vertex #%u/%u (stride 0x%x val=%g)", vi, raw_n, stride, bad_val);
                    if (EmitIncident(inc)) ++frame_emits;
                    break;
                }
            }
        }
    }

    if (!(flags & kCheckBones) || n_pal == 0) return;

    for (u32 k = 0; k < n_pal; ++k) {
        const u64 pkey = bases[k] ^ (u64(count[k]) << 48);
        if (!seen_palettes.insert(pkey).second) continue;
        for (u32 r = 0; r < count[k]; ++r) {
            const float* m = pal[k] + r * 16;
            u32 bad_col = 0;
            float metric = 0.0f;
            if (!ValidBone(m, &bad_col, &metric)) {
                if (frame_emits < 16) {
                    Incident inc{};
                    inc.frame = submit_id;
                    inc.reason = kBoomBadBone;
                    inc.draw_idx = draw_idx;
                    inc.vs_addr = vs_addr;
                    inc.addr = bases[k] + u64(r) * 0x40;
                    inc.end_addr = bases[k] + u64(count[k]) * 0x40;
                    inc.elem_idx = r;
                    inc.aux0 = count[k];
                    inc.aux1 = regs[k];
                    inc.val0 = metric;
                    inc.val1 = float(bad_col);
                    std::memcpy(inc.dwords, m, 64);
                    std::snprintf(inc.note, sizeof(inc.note), "bad bone #%u/%u col=%u val=%g", r, count[k], bad_col, metric);
                    if (EmitIncident(inc)) ++frame_emits;
                }
                break;
            }
        }
    }

    if (n_pal == 2) {
        const u32 shared = std::min(count[0], count[1]);
        const u64 vkey = bases[0] ^ (u64(shared) << 48);
        if (seen_vel_palettes.insert(vkey).second) {
            const float split_lim = cfg.velocity_split_dist;
            for (u32 r = 0; r < shared; ++r) {
                const float* a = pal[0] + r * 16 + 12;
                const float* b = pal[1] + r * 16 + 12;
                const float d = std::fabs(a[0] - b[0]) + std::fabs(a[1] - b[1]) + std::fabs(a[2] - b[2]);
                if (!(d < split_lim) && frame_emits < 16) {
                    Incident inc{};
                    inc.frame = submit_id;
                    inc.reason = kBoomVelocitySplit;
                    inc.draw_idx = draw_idx;
                    inc.vs_addr = vs_addr;
                    inc.addr = bases[0] + u64(r) * 0x40;
                    inc.end_addr = bases[1] + u64(r) * 0x40;
                    inc.elem_idx = r;
                    inc.aux0 = count[0];
                    inc.aux1 = count[1];
                    inc.val0 = d;
                    std::memcpy(inc.dwords, pal[0] + r * 16, 64);
                    std::snprintf(inc.note, sizeof(inc.note), "velocity palette split bone #%u d=%g", r, d);
                    if (EmitIncident(inc)) ++frame_emits;
                    break;
                }
            }
        }
    }

    // Root-relative bone jump detection across frames, keyed by bone count (one check per palette per frame).
    const u32 nb = count[0];
    const u64 jkey = bases[0] ^ (u64(nb) << 48);
    if (nb >= 2 && vs_addr && seen_jump_palettes.insert(jkey).second) {
        PoseEntry cur;
        cur.frame = submit_id;
        cur.pos.resize(nb);
        bool all_finite = true;
        for (u32 r = 0; r < nb; ++r) {
            const float* m = pal[0] + r * 16;
            if (!std::isfinite(m[12]) || !std::isfinite(m[13]) || !std::isfinite(m[14])) {
                all_finite = false;
                break;
            }
            cur.pos[r] = {m[12], m[13], m[14]};
        }
        if (all_finite) {
            cur.anchor = ComputeAnchor(cur.pos);
            // Instances of one model share bone count and often bone 0 at object origin: pair by coordinate-wise median
            // anchor so another instance or a single exploding bone cannot hijack matching, and measure jumps from it.
            if (const auto it = pose_history.find(nb); it != pose_history.end()) {
                const float jump_lim = cfg.jump_threshold;
                float best_worst = INFINITY, best_anchor = 0.0f;
                u32 best_bone = 0, best_over = 0;
                bool matched_prev = false;
                for (const PoseEntry& prev : it->second) {
                    if (prev.frame >= submit_id || submit_id - prev.frame > 3 || prev.pos.size() != nb) continue;
                    const float dx = cur.anchor[0] - prev.anchor[0], dy = cur.anchor[1] - prev.anchor[1], dz = cur.anchor[2] - prev.anchor[2];
                    const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (d > cfg.root_match_dist) continue;
                    float worst = -1.0f;
                    u32 bone = 0, over = 0;
                    for (u32 r = 0; r < nb; ++r) {
                        const float jx = (cur.pos[r][0] - cur.anchor[0]) - (prev.pos[r][0] - prev.anchor[0]);
                        const float jy = (cur.pos[r][1] - cur.anchor[1]) - (prev.pos[r][1] - prev.anchor[1]);
                        const float jz = (cur.pos[r][2] - cur.anchor[2]) - (prev.pos[r][2] - prev.anchor[2]);
                        const float j = std::sqrt(jx * jx + jy * jy + jz * jz);
                        over += j >= jump_lim;
                        if (j > worst) worst = j, bone = r;
                    }
                    if (!matched_prev || worst < best_worst)
                        matched_prev = true, best_worst = worst, best_anchor = d, best_bone = bone, best_over = over;
                }
                const float worst_jump = best_worst;
                const bool has_jump = matched_prev && std::isfinite(best_worst) && best_worst >= jump_lim;
                if (has_jump && frame_emits < 16) {
                    Incident inc{};
                    inc.frame = submit_id;
                    inc.reason = kBoomBoneJump;
                    inc.draw_idx = draw_idx;
                    inc.vs_addr = vs_addr;
                    inc.addr = bases[0] + u64(best_bone) * 0x40;
                    inc.end_addr = bases[0] + u64(nb) * 0x40;
                    inc.elem_idx = best_bone;
                    inc.aux0 = nb;
                    inc.aux1 = n_verts;
                    inc.val0 = worst_jump;
                    inc.val1 = best_anchor;
                    std::memcpy(inc.dwords, pal[0] + best_bone * 16, 64);
                    std::snprintf(inc.note, sizeof(inc.note), "bone #%u/%u jumped %g (anchor d=%g, %u bones over)", best_bone, nb, worst_jump, best_anchor, best_over);
                    if (EmitIncident(inc)) ++frame_emits;
                }
            }
            pose_pending.emplace_back(nb, std::move(cur));
        }
    }
}

void WalkBuffer(const u32* dw, u32 count, u32 depth, u64 submit_id, u32 flags,
                u32& draw_idx, u32& audited_draws, u32& frame_emits) {
    if (!dw || depth > 4) return;
    for (u32 i = 0; i < count;) {
        const u32 hdr = dw[i];
        if ((hdr >> 30) != 3) {
            ++i;
            continue;
        }
        const u32 cnt = ((hdr >> 16) & 0x3FFF) + 1;
        const u32 op = (hdr >> 8) & 0xFF;
        if (i + 1 + cnt > count) break;
        const u32* b = dw + i + 1;
        switch (op) {
        case 0x12:
            std::memset(sh_regs, 0, sizeof(sh_regs));
            break;
        case 0x76:
            if (cnt >= 1 && b[0] < 0x400)
                std::memcpy(sh_regs + b[0], b + 1, std::min<u32>(cnt - 1, 0x400 - b[0]) * 4);
            break;
        case 0x3F:
            if (cnt >= 3) {
                const u64 ib_addr = u64(b[0]) | (u64(b[1] & 0xFFFF) << 32);
                const u32 ib_dw = b[2] & 0xFFFFF;
                if (ib_addr >= 0x10000 && !(ib_addr & 3) && ib_dw > 0 && GuestMemory::Readable(ib_addr, u64(ib_dw) * 4))
                    WalkBuffer(reinterpret_cast<const u32*>(ib_addr), ib_dw, depth + 1, submit_id, flags, draw_idx, audited_draws, frame_emits);
                if (b[2] & (1u << 20)) return;
            }
            break;
        case 0x27:
        case 0x2D:
        case 0x35: {
            const u32 cur_idx = draw_idx++;
            const u32 n_verts = op == 0x2D ? (cnt >= 1 ? b[0] : 0) : op == 0x27 ? (cnt >= 4 ? b[3] : 0) : (cnt >= 3 ? b[2] : 0);
            if (audited_draws < cfg.max_draws_audit) {
                ++audited_draws;
                AuditDraw(submit_id, cur_idx, n_verts, flags, frame_emits);
            }
            break;
        }
        default: break;
        }
        i += cnt + 1;
    }
}

void ArmGuards(u64 submit_id, const std::vector<std::pair<u64, u64>>& guard_arenas) {
    struct Prep {
        GuardSlot slot;
    };
    Prep preps[kMaxGuards]{};
    u32 n_prep = 0;

    for (const auto& [lo, hi] : guard_arenas) {
        if (hi <= lo || n_prep >= kMaxGuards) continue;
        if (!GuestMemory::Readable(lo, hi - lo)) continue;
        const u64 p0 = (lo + kPageSize - 1) & ~(kPageSize - 1);
        const u64 p1 = hi & ~(kPageSize - 1);
        const u64 h = Gpu::PieceHash::Hash(reinterpret_cast<const void*>(lo), hi - lo);
        preps[n_prep++].slot = GuardSlot{
            .submit_id = submit_id,
            .lo = lo,
            .hi = hi,
            .p0 = p0,
            .p1 = p1,
            .pre_hash = h,
            .old_prot = 0,
            .active = true,
            .ro_armed = false,
            .faulted = false,
        };
    }
    if (!n_prep) return;

    SpinGuard lk(guard_lock);
    for (u32 k = 0; k < n_prep; ++k) {
        GuardSlot& src = preps[k].slot;
        // Clear any stale guard slot whose protected region overlaps the new range.
        for (GuardSlot& existing : guard_slots) {
            if (!existing.active) continue;
            if (existing.lo < src.hi && src.lo < existing.hi) {
                if (existing.ro_armed) {
                    UnprotectRange(existing.p0, existing.p1, existing.old_prot);
                    existing.ro_armed = false;
                    info.armed_guards.fetch_sub(1, std::memory_order_acq_rel);
                }
                existing.active = false;
                active_guard_slots.fetch_sub(1, std::memory_order_acq_rel);
            }
        }
        GuardSlot* dst = nullptr;
        for (GuardSlot& existing : guard_slots) {
            if (!existing.active) {
                dst = &existing;
                break;
            }
        }
        if (!dst) break;
        *dst = src;
        // The bytes as submitted, for the post-write diff (the hash is taken from the copy so both describe one moment).
        if (auto& snap = guard_snaps[dst - guard_slots]; dst->hi - dst->lo <= kMaxGuardSnap) {
            snap.assign(reinterpret_cast<const u8*>(dst->lo), reinterpret_cast<const u8*>(dst->hi));
            dst->pre_hash = Gpu::PieceHash::Hash(snap.data(), snap.size());
        } else {
            snap.clear();
        }
        active_guard_slots.fetch_add(1, std::memory_order_acq_rel);
#ifdef _WIN32
        if (dst->p1 > dst->p0) {
            DWORD old_p = 0;
            if (VirtualProtect(reinterpret_cast<void*>(dst->p0), SIZE_T(dst->p1 - dst->p0), PAGE_READONLY, &old_p)) {
                dst->old_prot = u32(old_p);
                dst->ro_armed = true;
                info.armed_guards.fetch_add(1, std::memory_order_acq_rel);
                recent_guards[recent_guard_head++ & (kRecentGuards - 1)] = {dst->p0, dst->p1};
                ever_armed_guard.store(true, std::memory_order_release);
            }
        }
#endif
    }
}

void FlushPendingPoses(u64 submit_id) {
    for (auto it = pose_history.begin(); it != pose_history.end();) {
        auto& vec = it->second;
        vec.erase(std::remove_if(vec.begin(), vec.end(),
                                 [&](const PoseEntry& p) { return p.frame >= submit_id || submit_id - p.frame > 3; }),
                  vec.end());
        if (vec.empty()) it = pose_history.erase(it);
        else ++it;
    }
    for (auto& [key, entry] : pose_pending) {
        auto& vec = pose_history[key];
        if (vec.size() < 256) vec.push_back(std::move(entry));
    }
    pose_pending.clear();
}

} // namespace

namespace {
const char* ReasonName(u32 r) {
    static constexpr const char* names[]{"bad-bone", "velocity-split", "bone-jump", "bad-vertex", "guard-fault", "post-write",
                                         "flip-before-copy", "stale-read"};
    for (u32 i = 0; i < 8; ++i)
        if (r & (1u << i)) return names[i];
    return "incident";
}
// A code address as the tools name it: EBOOT VA ("0x0112bf2a"), guest module + offset ("libc+0x2ff0b"), or the port.
std::string CodeLoc(u64 a) {
    if (g_guest_base && a >= g_guest_base && a < g_guest_base + kEbootCodeSpan) return std::format("{:#010x}", a - g_guest_base + 0x1000000);
    const auto* linker = Common::Singleton<Core::Linker>::Instance();
    for (s32 i = 1; const Core::Module* m = linker->GetModule(i); ++i)
        if (a >= m->GetBaseAddress() && a < m->GetBaseAddress() + m->aligned_base_size)
            return std::format("{}+{:#x}", m->file.stem().string(), a - m->GetBaseAddress());
#ifdef _WIN32
    HMODULE mod{};
    char path[MAX_PATH]{};
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, reinterpret_cast<LPCSTR>(a), &mod) &&
        GetModuleFileNameA(mod, path, MAX_PATH))
        return std::format("{}+{:#x}", std::filesystem::path(path).filename().string(), a - reinterpret_cast<u64>(mod));
#endif
    return std::format("{:#x}", a);
}
std::string Hex(u64 v) { return std::format("\"{:#x}\"", v); }
// The incident as gowscope decodes it (boom report reads these; field names match boomRead's).
std::string IncidentJson(const Incident& inc, const std::vector<LiveDebug::Writer>& writers, bool screen, bool draws) {
    std::string j = std::format("{{\"seq\": {}, \"frame\": {}, \"reason\": \"{}\", \"reasonMask\": {}, \"addr\": {}, \"endAddr\": {}, \"drawIdx\": {}, "
                                "\"vsAddr\": {}, \"threadId\": {}, \"elemIdx\": {}, \"aux0\": {}, \"aux1\": {}, \"val0\": {}, \"val1\": {}, \"frozen\": true",
                                inc.seq, inc.frame, ReasonName(inc.reason), inc.reason, Hex(inc.addr), Hex(inc.end_addr),
                                inc.draw_idx == ~0u ? std::string("null") : std::to_string(inc.draw_idx), inc.vs_addr ? Hex(inc.vs_addr) : "null",
                                inc.thread_id, inc.elem_idx, inc.aux0, inc.aux1, std::isfinite(inc.val0) ? inc.val0 : 0.0f, std::isfinite(inc.val1) ? inc.val1 : 0.0f);
    std::string note;
    for (const char* c = inc.note; *c && c < inc.note + sizeof(inc.note); ++c) note += *c == '"' || *c == '\\' ? '\'' : *c;
    j += std::format(", \"note\": \"{}\"", note);
    j += inc.rip_va ? std::format(", \"rip\": {{\"va\": \"{:#010x}\"}}", inc.rip_va) : std::string(", \"rip\": null");
    j += ", \"stackRaw\": [";
    for (u32 i = 0; i < std::min<u32>(inc.stack_count, 8); ++i) j += std::format("{}{}", i ? ", " : "", inc.stack_va[i]);
    j += "], \"dwords\": [";
    for (u32 i = 0; i < 16; ++i) j += std::format("{}\"{:08x}\"", i ? ", " : "", inc.dwords[i]);
    j += "]";
    if (inc.alloc_caller_va)
        j += std::format(", \"allocCaller\": {{\"va\": \"{:#x}\", \"size\": {}, \"base\": {}}}", inc.alloc_caller_va, inc.alloc_size, Hex(inc.alloc_addr));
    if (inc.gpu_size) {
        j += std::format(", \"gpuRange\": {{\"lo\": {}, \"size\": {}, \"end\": {}", Hex(inc.gpu_lo), inc.gpu_size, Hex(inc.gpu_lo + inc.gpu_size));
        if (inc.gpu_owner_caller)
            j += std::format(", \"owner\": {{\"base\": {}, \"size\": {}, \"end\": {}, \"caller\": \"{:#x}\"}}", Hex(inc.gpu_owner_base), inc.gpu_owner_size,
                             Hex(inc.gpu_owner_base + inc.gpu_owner_size), inc.gpu_owner_caller);
        j += "}";
    }
    j += ", \"writers\": [";
    for (size_t w = 0; w < writers.size() && w < 16; ++w) {
        j += std::format("{}{{\"pc\": \"{}\", \"count\": {}, \"thread\": {}, \"callers\": [", w ? ", " : "", CodeLoc(writers[w].rip), writers[w].count,
                         writers[w].thread);
        for (u32 c = 0; c < 4 && writers[w].callers[c]; ++c) j += std::format("{}\"{}\"", c ? ", " : "", CodeLoc(writers[w].callers[c]));
        j += "]}";
    }
    j += "]";
    j += std::format(", \"captures\": {{\"screen\": {}, \"draws\": {}}}}}\n", screen ? "\"screen.png\"" : "null", draws ? "\"draws.txt\"" : "null");
    return j;
}
// The bytes whose writers matter: an arena diff's first runs, a guard fault's address, a bone's matrix (translation row
// first).
std::vector<u64> WatchTargets(const Incident& inc) {
    std::vector<u64> a;
    if ((inc.elem_idx & kDiag) && (inc.reason & (kBoomPostSubmitWrite | kBoomStaleRead)) && inc.stack_count >= 2) {
        const u64 base = inc.addr - inc.stack_va[0];
        for (u32 r = 0; r + 1 < inc.stack_count && a.size() < 4; r += 2) a.push_back((base + inc.stack_va[r]) & ~3ull);
    } else if (inc.reason & kBoomGuardFault) {
        a.push_back(inc.addr & ~3ull);
    } else if (inc.reason & (kBoomBadBone | kBoomBoneJump | kBoomVelocitySplit)) {
        a.push_back(inc.addr + 48), a.push_back(inc.addr);
    } else if (inc.reason & kBoomBadVertex) {
        a.push_back(inc.addr & ~3ull);  // the bad float
    }
    return a;
}
std::string Summary() {
    std::scoped_lock lock(auto_mutex);
    std::vector<const Finding*> all;
    for (const auto& [k, f] : findings) all.push_back(&f);
    std::sort(all.begin(), all.end(), [](const Finding* a, const Finding* b) { return a->count > b->count; });
    std::string out = "count  reason            frames             collected  first note\n";
    for (const Finding* f : all)
        out += std::format("{:6} {:17} {:>8}-{:<8} {:9}  {}\n", f->count, ReasonName(f->reason), f->first, f->last,
                           f->collected ? std::format("#{}", f->seq) : "-", std::string_view(f->note, strnlen(f->note, sizeof(f->note))));
    return out;
}
void Collect(const Incident& inc) {
    namespace fs = std::filesystem;
    std::error_code ec;
    const fs::path report = DumpArchive::Path(DumpArchive::Kind::Glitch), dir = report.parent_path() / std::format("boom-collect-{}", inc.seq);
    fs::create_directories(dir, ec);
    const auto wait_held = [] {
        for (int i = 0; i < 300 && !LiveFrame::Held(); ++i) std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return LiveFrame::Held();
    };
    const bool held = wait_held();
    if (held) LiveFrame::AutoCapture(LiveFrame::kAutoScreen | LiveFrame::kAutoDraws, dir.string().c_str(), 30000);
    std::vector<LiveDebug::Writer> writers;
    if (const auto targets = WatchTargets(inc); !targets.empty())
        writers = LiveDebug::WatchWrites(targets, 4, [&] {
            if (held) LiveFrame::AutoStep(4, 5000);
            else std::this_thread::sleep_for(std::chrono::milliseconds(100));
        });
    LiveFrame::AutoThaw();
    const std::string name = std::format("boom/{:05}-{}", inc.seq, ReasonName(inc.reason));
    const bool screen = fs::exists(dir / "screen.png", ec), draws = fs::exists(dir / "draws.txt", ec);
    constexpr auto glitch = DumpArchive::Kind::Glitch;
    DumpArchive::Add(name + "/incident.json", IncidentJson(inc, writers, screen, draws), glitch);
    if (screen) DumpArchive::AdoptFile(name + "/screen.png", dir / "screen.png", glitch);
    if (draws) DumpArchive::AdoptFile(name + "/draws.txt", dir / "draws.txt", glitch);
    fs::remove_all(dir, ec);
    DumpArchive::Add("boom/summary.txt", Summary(), glitch);
    DumpArchive::Flush(glitch);
    Gow3::Log(std::format("LiveBoom: collected {} ({}) into {}", name, std::string_view(inc.note, strnlen(inc.note, sizeof(inc.note))),
                          report.filename().string()));
}
std::jthread collector;
void RunCollector(const std::stop_token& stop) {
    for (;;) {
        Incident job;
        {
            std::unique_lock lock(auto_mutex);
            auto_cv.wait(lock, stop, [] { return !auto_jobs.empty(); });
            if (stop.stop_requested()) return;
            job = auto_jobs.front();
            auto_jobs.pop_front();
        }
        Collect(job);
    }
}
std::atomic<bool> veh_to_front{false};  // the guard handler goes back to the front once the renderer's tracker is installed
} // namespace

void Install(uintptr_t guest_base) {
    g_guest_base = guest_base;
    info.eboot_base = u64(guest_base);
    info.allocs = alloc_ring, info.alloc_cap = kAllocCap;
#ifdef _WIN32
    if (!veh_handle) veh_handle = AddVectoredExceptionHandler(1, OnGuardFault);
#endif
    if (!DebugAuto("GOW3_LIVE_BOOM")) return;
    // Automatic collection: bones, vertex streams, the arena race guards, allocation callers; no delay.
    cfg.flags = kEnabled | kCheckBones | kCheckStream | kRaceGuard | kTrackAllocs | kAutoFreeze | kAutoCollect;
    cfg.gpu_delay_us = 0;
    active.store(cfg.flags, std::memory_order_release);
    veh_to_front.store(true, std::memory_order_release);
    collector = std::jthread(RunCollector);
    Gow3::Log("LiveBoom: automatic collection on (GOW3_LIVE_BOOM=0 turns it off); each finding goes to its own GOW3-glitch-<date>_<time>.zip");
}

void Shutdown() {
    if (collector.joinable()) {
        collector.request_stop();
        auto_cv.notify_all();
        collector.join();
    }
    if (!findings.empty()) DumpArchive::Add("boom/summary.txt", Summary());
    active.store(0, std::memory_order_release);
    gpu_delay_us.store(0, std::memory_order_release);
    DisarmAllGuards();
#ifdef _WIN32
    if (veh_handle) {
        RemoveVectoredExceptionHandler(veh_handle);
        veh_handle = nullptr;
    }
#endif
}

void RecordAlloc(u64 addr, u32 size, u32 caller_va, u64 arena_desc) {
    const u64 idx = alloc_head.fetch_add(1, std::memory_order_relaxed);
    AllocRec& slot = alloc_ring[idx & (kAllocCap - 1)];
    slot.seq.store(0, std::memory_order_release);
    slot.addr = addr;
    slot.desc = arena_desc;
    slot.size = size;
    slot.caller_va = caller_va;
    slot.thread = ThreadId();
    slot.seq.store(idx + 1, std::memory_order_release);
    info.allocs_recorded.fetch_add(1, std::memory_order_relaxed);
}

void BeforeArenaReset(u64 arena0, u64 arena1) {
    if (!Wanted(kRaceGuard)) return;
    struct ArenaSpan {
        u64 lo = 0, hi = 0;
    } spans[2];
    u32 n_spans = 0;
    for (u64 desc : {arena0, arena1}) {
        if (!desc || !GuestMemory::Readable(desc, 24)) continue;
        const u64 base = *reinterpret_cast<const u64*>(desc + 8);
        const u64 end = *reinterpret_cast<const u64*>(desc + 16);
        if (base && end > base) spans[n_spans++] = {base, end};
    }
    if (!n_spans) return;

    struct Overlap {
        u64 submit_id = 0, lo = 0, hi = 0;
    } hits[kMaxGuards]{};
    u32 n_hits = 0;
    {
        SpinGuard lk(guard_lock);
        for (GuardSlot& s : guard_slots) {
            if (!s.active) continue;
            bool overlaps = false;
            for (u32 k = 0; k < n_spans; ++k) {
                if (s.lo < spans[k].hi && spans[k].lo < s.hi) {
                    overlaps = true;
                    break;
                }
            }
            if (!overlaps) continue;
            if (s.ro_armed) {
                UnprotectRange(s.p0, s.p1, s.old_prot);
                s.ro_armed = false;
                info.armed_guards.fetch_sub(1, std::memory_order_acq_rel);
            }
            s.active = false;
            active_guard_slots.fetch_sub(1, std::memory_order_acq_rel);
            s.pre_hash = 0;
            if (n_hits < kMaxGuards) hits[n_hits++] = {s.submit_id, s.lo, s.hi};
        }
        for (StagedSnap& ss : staged_snaps) {
            if (!ss.hash) continue;
            for (u32 k = 0; k < n_spans; ++k) {
                if (ss.lo < spans[k].hi && spans[k].lo < ss.hi) {
                    ss = {};
                    break;
                }
            }
        }
    }
    for (u32 k = 0; k < n_hits; ++k) {
        Incident inc{};
        inc.frame = hits[k].submit_id;
        inc.reason = kBoomFlipBeforeCopy;
        inc.addr = hits[k].lo;
        inc.end_addr = hits[k].hi;
        inc.aux0 = u32(std::min<u64>(hits[k].hi - hits[k].lo, 0xFFFFFFFFu));
        std::snprintf(inc.note, sizeof(inc.note), "FlipArenas resetting frame %llu arena before AfterStage",
                      static_cast<unsigned long long>(hits[k].submit_id));
        EmitIncident(inc);
    }
}

void BeforeSubmit(u64 submit_id,
                  const std::vector<std::pair<const u32*, u32>>& buffers,
                  const std::vector<std::pair<u64, u64>>& guard_arenas,
                  const std::vector<std::pair<u64, u64>>& resting_arenas,
                  const std::vector<std::pair<u64, u64>>& other_half_arenas,
                  const std::vector<std::pair<u64, u64>>& regions) {
    const u32 f = active.load(std::memory_order_acquire);
    if (!(f & kEnabled)) return;

    info.audits_run.fetch_add(1, std::memory_order_relaxed);
    if (reset_poses.exchange(false, std::memory_order_acq_rel)) {
        pose_history.clear();
        pose_pending.clear();
    }

    // The previous frame's half arena changed after it was staged: what changed now; who reads it is known after this
    // frame's audit below (the draws that would read the stale mirror copy).
    std::vector<StaleHalf> stale_halves;
    if ((f & kRaceGuard) && !other_half_arenas.empty()) {
        StagedSnap snaps[kMaxStagedSnaps]{};
        {
            SpinGuard lk(guard_lock);
            std::copy_n(staged_snaps, kMaxStagedSnaps, snaps);
        }
        for (const auto& [base, end] : other_half_arenas) {
            if (end <= base) continue;
            for (u32 si = 0; si < kMaxStagedSnaps; ++si) {
                const StagedSnap& ss = snaps[si];
                if (!ss.hash || ss.lo < base || ss.hi > end || ss.hi <= ss.lo) continue;
                if (!GuestMemory::Readable(ss.lo, ss.hi - ss.lo)) continue;
                const u64 size = ss.hi - ss.lo;
                const u8* now = reinterpret_cast<const u8*>(ss.lo);
                const u64 cur_h = Gpu::PieceHash::Hash(now, size);
                if (cur_h == ss.hash) continue;
                StaleHalf h{{}, {}, {}, ss.lo, size};
                {
                    SpinGuard lk(guard_lock);
                    if (staged_snaps[si].lo == ss.lo && staged_snaps[si].hash == ss.hash) {
                        h.pre = staged_bytes[si];
                        staged_snaps[si].hash = cur_h;  // reported once; the next change is against this state
                        if (staged_bytes[si].size() == size) staged_bytes[si].assign(now, now + size);
                    }
                }
                if (h.pre.size() == size) h.d = DiffBytes(h.pre.data(), now, size);
                else h.d.changed = size, h.d.first = 0, h.d.last = size, h.d.runs = {{0, size}};
                h.inc.frame = submit_id;
                h.inc.reason = kBoomStaleRead;
                h.inc.aux1 = u32(cur_h ^ ss.hash);
                if (stale_halves.size() < 8) stale_halves.push_back(std::move(h));
            }
        }
    }

    if (f & (kCheckBones | kCheckStream | kRaceGuard)) {
        seen_palettes.clear();
        seen_streams.clear();
        seen_vel_palettes.clear();
        seen_jump_palettes.clear();
        pose_pending.clear();
        if (f & (kRaceGuard | kCheckStream)) BuildRegionLists(resting_arenas, regions);

        if (f & kRaceGuard) draw_reads[submit_id % kReadFrames].clear(), draw_reads_frame[submit_id % kReadFrames] = submit_id;
        u32 draw_idx = 0, audited_draws = 0, frame_emits = 0;
        for (const auto& [dw, count] : buffers) WalkBuffer(dw, count, 0, submit_id, f, draw_idx, audited_draws, frame_emits);
        if (f & kCheckBones) FlushPendingPoses(submit_id);
    }

    if (!stale_halves.empty()) {  // judged when this frame is staged: then its GPU reads are all known
        SpinGuard lk(pending_lock);
        for (StaleHalf& h : stale_halves) pending_stale.push_back(std::move(h));
    }
    if (f & kRaceGuard) ArmGuards(submit_id, guard_arenas);
}

// Pending incidents of frames up to `submit_id`, now that its reads are known: guard faults with the readers of the
// block written, the previous half's stale bytes with the readers among this frame's work.
void EmitPending(u64 submit_id) {
    Incident faults[kMaxPendingFaults];
    u32 nf = 0;
    std::vector<StaleHalf> stale;
    {
        SpinGuard lk(pending_lock);
        for (u32 i = 0; i < n_pending_faults;)
            if (pending_faults[i].frame <= submit_id) faults[nf++] = pending_faults[i], pending_faults[i] = pending_faults[--n_pending_faults];
            else ++i;
        for (auto it = pending_stale.begin(); it != pending_stale.end();)
            if (it->inc.frame <= submit_id) stale.push_back(std::move(*it)), it = pending_stale.erase(it);
            else ++it;
    }
    for (u32 i = 0; i < nf; ++i) {
        Incident& inc = faults[i];
        u64 alloc_addr = 0;
        u32 caller = 0, size = 0;
        if (Wanted(kTrackAllocs)) FindAlloc(inc.addr, caller, size, alloc_addr);
        const u64 lo = size ? alloc_addr : inc.addr & ~15ull, hi = size ? alloc_addr + size : lo + 16;
        const Readers rd = ReadersOf(inc.frame, lo, {{0, hi - lo}});
        inc.aux1 = rd.count;
        if (rd.count) inc.draw_idx = rd.draw, inc.vs_addr = rd.vs;
        inc.elem_idx |= kDiag | (rd.count || rd.gpu ? kPwRead : 0) | ReaderBits(rd);
        PutGpuOwner(inc, rd);
        if (rd.gpu) {
            const size_t n = std::strlen(inc.note);
            std::snprintf(inc.note + n, sizeof(inc.note) - n, "; gpu %llx+%llx", static_cast<unsigned long long>(rd.gpu_lo),
                          static_cast<unsigned long long>(rd.gpu_hi - rd.gpu_lo));
        }
        EmitIncident(inc);
    }
    for (StaleHalf& h : stale) {
        const Readers rd = ReadersOf(h.inc.frame, h.lo, h.d.runs);
        const u8* now = reinterpret_cast<const u8*>(h.lo);
        PutDiff(h.inc, h.lo, h.pre.size() == h.size ? h.pre.data() : nullptr, now, h.size, h.d, rd, 0, 0,
                (h.pre.size() == h.size ? 0 : kPwNoSnapshot) | kPwNoGuard);
        std::snprintf(h.inc.note, sizeof(h.inc.note), "previous half changed after staging: %u B/%u runs%s", h.inc.aux0, h.inc.aux1,
                      rd.gpu ? "; read by GPU" : rd.gpu_known ? "" : "; GPU reads unknown");
        PutGpuOwner(h.inc, rd);
        if (rd.gpu) {
            const size_t n = std::strlen(h.inc.note);
            std::snprintf(h.inc.note + n, sizeof(h.inc.note) - n, " %llx+%llx", static_cast<unsigned long long>(rd.gpu_lo),
                          static_cast<unsigned long long>(rd.gpu_hi - rd.gpu_lo));
        }
        EmitIncident(h.inc);
    }
}

void BeginGpuFrame(u64 submit_id) {
    if (!submit_id) {
        gpu_frame.store(0, std::memory_order_release);
        return;
    }
    const u32 slot = u32(submit_id % kReadFrames);
    {
        SpinGuard lk(gpu_reads_lock);
        gpu_reads[slot].clear();
        gpu_reads_frame[slot] = submit_id;
        gpu_sorted_frame[slot] = 0;
    }
    gpu_frame.store(submit_id, std::memory_order_release);
}
void NoteGpuRead(u64 lo, u64 hi) {
    const u64 f = gpu_frame.load(std::memory_order_acquire);
    if (!f || hi <= lo) return;
    const u32 slot = u32(f % kReadFrames);
    SpinGuard lk(gpu_reads_lock);
    if (gpu_reads_frame[slot] != f) return;
    gpu_reads[slot].push_back({lo, hi});
}

void AfterStage(u64 submit_id) {
#ifdef _WIN32
    if (veh_to_front.exchange(false, std::memory_order_acq_rel) && veh_handle) {
        if (void* fresh = AddVectoredExceptionHandler(1, OnGuardFault)) {
            RemoveVectoredExceptionHandler(veh_handle);
            veh_handle = fresh;
        }
    }
#endif
    struct Released {
        GuardSlot s;
        u32 prot = 0;  // of the guarded pages at the copy (0: not queried)
        bool lost = false, armed = false;
    };
    Released released[kMaxGuards]{};
    static thread_local std::vector<u8> snaps[kMaxGuards];  // swapped with the slots' copies (no reallocation per frame)
    u32 n_rel = 0;
    if (active_guard_slots.load(std::memory_order_relaxed) != 0) {
        SpinGuard lk(guard_lock);
        for (GuardSlot& s : guard_slots) {
            if (!s.active || s.submit_id > submit_id) continue;
            Released r{s};
            r.armed = s.ro_armed;
#ifdef _WIN32
            if (s.ro_armed) {  // still read-only, all of it? A region shorter than the guard means part changed protection.
                MEMORY_BASIC_INFORMATION mi{};
                if (VirtualQuery(reinterpret_cast<void*>(s.p0), &mi, sizeof(mi))) {
                    r.prot = mi.Protect;
                    r.lost = mi.Protect != PAGE_READONLY || reinterpret_cast<u64>(mi.BaseAddress) + mi.RegionSize < s.p1;
                }
            }
#endif
            if (s.ro_armed) {
                UnprotectRange(s.p0, s.p1, s.old_prot);
                s.ro_armed = false;
                info.armed_guards.fetch_sub(1, std::memory_order_acq_rel);
            }
            if (n_rel < kMaxGuards) std::swap(snaps[n_rel], guard_snaps[&s - guard_slots]), released[n_rel++] = r;
            s.active = false;
            active_guard_slots.fetch_sub(1, std::memory_order_acq_rel);
        }
    }
    if (!Wanted(kRaceGuard)) return;

    StagedSnap updates[kMaxGuards]{};
    u32 n_upd = 0;
    for (u32 k = 0; k < n_rel; ++k) {
        const GuardSlot& s = released[k].s;
        if (s.hi <= s.lo || !GuestMemory::Readable(s.lo, s.hi - s.lo)) continue;
        const u64 post_hash = Gpu::PieceHash::Hash(reinterpret_cast<const void*>(s.lo), s.hi - s.lo);
        if (!s.faulted && s.pre_hash && post_hash != s.pre_hash) {
            // What changed, where (guarded pages or the edges), the guard's state at the copy, and who reads it.
            const std::vector<u8>& pre = snaps[k];
            const u8* now = reinterpret_cast<const u8*>(s.lo);
            const u64 size = s.hi - s.lo;
            u32 flags = (released[k].lost ? kPwGuardLost : 0) | (released[k].armed ? 0 : kPwNoGuard);
            Diff d;
            if (pre.size() == size) d = DiffBytes(pre.data(), now, size);
            else flags |= kPwNoSnapshot, d.changed = size, d.first = 0, d.last = size, d.runs = {{0, size}};
            const Readers rd = ReadersOf(s.submit_id, s.lo, d.runs);
            Incident inc{};
            inc.frame = s.submit_id;
            inc.reason = kBoomPostSubmitWrite;
            inc.elem_idx = (released[k].prot & 0xFF) << 8;
            PutDiff(inc, s.lo, pre.size() == size ? pre.data() : nullptr, now, size, d, rd, s.p0, s.p1, flags);
            std::snprintf(inc.note, sizeof(inc.note), "%u B/%u runs after Submit (%g guarded, %g edge)%s%s", inc.aux0,
                          inc.aux1, inc.val0, inc.val1, released[k].lost ? "; guard lost" : "", rd.gpu ? "; read by GPU" : rd.gpu_known ? "" : "; GPU reads unknown");
            PutGpuOwner(inc, rd);
            if (rd.gpu) {
                const size_t n = std::strlen(inc.note);
                std::snprintf(inc.note + n, sizeof(inc.note) - n, " %llx+%llx", static_cast<unsigned long long>(rd.gpu_lo),
                              static_cast<unsigned long long>(rd.gpu_hi - rd.gpu_lo));
            }
            EmitIncident(inc);
        }
        if (post_hash && n_upd < kMaxGuards) updates[n_upd++] = {s.lo, s.hi, post_hash, s.submit_id};
    }
    if (n_upd) {
        SpinGuard lk(guard_lock);
        for (u32 k = 0; k < n_upd; ++k) {
            StagedSnap* dst = nullptr;
            for (StagedSnap& slot : staged_snaps) {
                if (slot.lo == updates[k].lo) { dst = &slot; break; }
                if (!dst && !slot.hash) dst = &slot;
            }
            if (!dst) {
                dst = &staged_snaps[0];
                for (StagedSnap& slot : staged_snaps)
                    if (slot.frame < dst->frame) dst = &slot;
            }
            *dst = updates[k];
            if (auto& bytes = staged_bytes[dst - staged_snaps]; dst->hi - dst->lo <= kMaxGuardSnap && GuestMemory::Readable(dst->lo, dst->hi - dst->lo))
                bytes.assign(reinterpret_cast<const u8*>(dst->lo), reinterpret_cast<const u8*>(dst->hi));
            else
                bytes.clear();
        }
    }
    EmitPending(submit_id);
}

} // namespace Gow3::LiveBoom

#ifdef _WIN32
#define GOW3_EXPORT extern "C" __declspec(dllexport)
#else
#define GOW3_EXPORT extern "C" __attribute__((visibility("default")))
#endif

GOW3_EXPORT const void* gow3_boom() { return &Gow3::LiveBoom::info; }

GOW3_EXPORT u64 gow3_boom_config(u32 op_flags) {
    using namespace Gow3::LiveBoom;
    if (!Gow3::DebugEnabled()) return 0;  // nothing is installed outside debug runs
    if (op_flags & kOpResetIgnores) {
        cfg.ignore_reasons = 0;
        cfg.ignore_vs_count = 0;
        std::memset(cfg.ignore_vs, 0, sizeof(cfg.ignore_vs));
        std::memset(cfg.ignore_callers, 0, sizeof(cfg.ignore_callers));
        cfg.ignore_caller_count = 0;
    }
    if (op_flags & kOpClearRing) {
        {
            SpinGuard lk(guard_lock);
            std::memset(staged_snaps, 0, sizeof(staged_snaps));
        }
        SpinGuard lk(emit_lock);
        info.seq.store(0, std::memory_order_release);
        info.total_detected.store(0, std::memory_order_relaxed);
        info.guard_faults.store(0, std::memory_order_relaxed);
        std::memset(ring, 0, sizeof(ring));
        reset_poses.store(true, std::memory_order_release);
    }
    if (op_flags & kOpApply) {
        if (!(cfg.flags & kEnabled) || !(cfg.flags & kRaceGuard)) DisarmAllGuards();
#ifdef _WIN32
        // Vectored handlers registered first-in-line run newest first: a handler added after this one (GuestMemory's page
        // tracker reopens a faulting page and resumes) would take a guard's fault for its own and the guard would never
        // see the write. Back to the front each time the guards are turned on.
        if ((cfg.flags & kEnabled) && (cfg.flags & kRaceGuard)) {
            if (void* fresh = AddVectoredExceptionHandler(1, OnGuardFault)) {
                if (veh_handle) RemoveVectoredExceptionHandler(veh_handle);
                veh_handle = fresh;
            }
        }
#endif
        gpu_delay_us.store((cfg.flags & kEnabled) ? std::min(cfg.gpu_delay_us, 50000u) : 0u, std::memory_order_release);
        active.store(cfg.flags, std::memory_order_release);
        Gow3::Log(std::format("LiveBoom: flags={:#x} trigger={:#x} delay_us={} jump={:g}",
                              cfg.flags, cfg.trigger_mask, gpu_delay_us.load(std::memory_order_relaxed), cfg.jump_threshold));
    }
    return info.seq.load(std::memory_order_acquire);
}
