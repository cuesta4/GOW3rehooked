// SPDX-License-Identifier: GPL-2.0-or-later
#include "debug/live_gpuprof.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <memory>
#include "orbis/common/slot_vector.h"
#include "patches/extras.h"

namespace Gow3::LiveGpuProf {
namespace {
enum : u32 { kRecords = 1, kLapped = 2, kSpike = 4 };  // Frame::ok bits (kLapped: set by the tools)
struct Frame {
    u64 seq;     // 1-based publish count of its ring
    u64 frame;   // the renderer's frame number (Submit's count)
    u64 rec_at;  // first record in its ring (monotonic index)
    u64 cpu_us;  // steady clock at retire
    float copy_ms, render_ms;  // copy start to copy end, copy end to frame end
    u32 n, ok;
};
struct Out {
    Rec rec;
    float start_ms, ms;  // start relative to the frame's copy start
};
static_assert(sizeof(Frame) == 48 && sizeof(Out) == 40);

// Readers take frames (head - frame_cap + 2, head] and their records; `rec_head` moves before records are overwritten, so a
// reader that sees rec_head - rec_at > rec_cap after copying knows they were. The arrays are reserved address space,
// committed as the ring first fills.
struct Ring {
    u32 frame_cap, rec_cap;
    Frame* frames{};
    Out* recs{};
    std::atomic<u64> head{0}, rec_head{0};
    u64 frames_committed = 0, recs_committed = 0;  // bytes
    template <class F> void Put(Frame f, F&& rec) {
        if (!frames) frames = Reserve<Frame>(frame_cap), recs = Reserve<Out>(rec_cap);
        const u64 at = rec_head.load(std::memory_order_relaxed), seq = head.load(std::memory_order_relaxed) + 1;
        Commit(frames, frames_committed, std::min<u64>(seq, frame_cap) * sizeof(Frame));
        Commit(recs, recs_committed, std::min<u64>(at + f.n, rec_cap) * sizeof(Out));
        rec_head.store(at + f.n, std::memory_order_release);
        for (u32 i = 0; i < f.n; ++i) recs[(at + i) % rec_cap] = rec(i);
        f.seq = seq, f.rec_at = at, frames[(seq - 1) % frame_cap] = f;
        head.store(seq, std::memory_order_release);
    }
    template <class T> static T* Reserve(u64 n) { return static_cast<T*>(Common::ReserveMemoryPages(n * sizeof(T))); }
    static void Commit(void* base, u64& committed, u64 need) {
        if (need <= committed) return;
        const u64 to = (need + (1ull << 20) - 1) & ~((1ull << 20) - 1);
        Common::CommitMemoryPages(static_cast<u8*>(base) + committed, to - committed), committed = to;
    }
};
static_assert(sizeof(Ring) == 56);

// Live: minutes of frame times at 300 FPS, ~10 s of GOW3_GPU_PROF=2 records (320 MB). Spikes: ~25 000 GOW3_GPU_PROF=2
// spike frames with their baselines (2.5 GB at most), only what was written is committed.
constexpr u32 kLiveFrames = 1u << 17, kLiveRecs = 1u << 23, kSpikeFrames = 1u << 20, kSpikeRecs = 1u << 26;
constexpr u32 kHistory = 64, kBaseline = 6;

struct Info {
    u32 version = 3, frame_size = sizeof(Frame), rec_size = sizeof(Out), pad = 0;
    Ring live{kLiveFrames, kLiveRecs}, spikes{kSpikeFrames, kSpikeRecs};
    std::atomic<u64> lost{0}, spike_count{0};
    std::atomic<s32> level{0};
    std::atomic<float> k{1.25f}, min_ms{0.5f};  // spike: GPU time above k x median and min_ms above it
};
static_assert(offsetof(Info, live) == 16 && offsetof(Info, spikes) == 72 && offsetof(Info, lost) == 128 && offsetof(Info, spike_count) == 136 &&
              offsetof(Info, level) == 144 && offsetof(Info, k) == 148 && offsetof(Info, min_ms) == 152);
Info info;
std::atomic<int> particle_mode{1};  // bit 0: half resolution enabled, bit 1: time particle draws

// Retire thread only.
float history[kHistory];
u64 history_n = 0;
Frame normal[kBaseline];  // the last normal frames (live ring indices)
u64 normal_n = 0, archived = 0;  // archived: the last live seq copied to the spike ring
} // namespace

int Level() { return info.level.load(std::memory_order_relaxed); }
// The profiler can temporarily disable half resolution without changing the saved menu setting.
static int EffectiveParticleMode(int mode) {
    return Extras::Enabled(Extras::Toggle::LighterParticles) ? mode : mode & ~1;
}
int ParticleMode() { return EffectiveParticleMode(particle_mode.load(std::memory_order_relaxed)); }
void SetLevel(int level) { info.level.store(level, std::memory_order_relaxed); }

void Publish(u64 frame, bool ok, const u64* ts, const Rec* in, u32 n, double tick_ms, int level) {
    if (!ok) return void(info.lost.fetch_add(1, std::memory_order_relaxed));
#ifdef GOW3_OFFLINE
    if (offline_sink) offline_sink(ts, in, n, tick_ms);
#endif
    const float copy = float((ts[1] - ts[0]) * tick_ms), render = float((ts[2] - ts[1]) * tick_ms), total = copy + render;
    history[history_n++ % kHistory] = total;
    bool spike = false;
    if (history_n >= 16) {
        float h[kHistory];
        const u32 hn = (u32)std::min<u64>(history_n, kHistory);
        std::copy_n(history, hn, h), std::nth_element(h, h + hn / 2, h + hn);
        const float med = h[hn / 2];
        spike = total > info.k.load(std::memory_order_relaxed) * med && total - med >= info.min_ms.load(std::memory_order_relaxed);
    }
    const u64 us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    Ring& live = info.live;
    const u32 fx = level == kFxNative ? 8u : level == kFxHalf ? 16u : 0u;
    live.Put({0, frame, 0, us, copy, render, n, kRecords | fx | (spike ? kSpike : 0u)}, [&](u32 i) {
        return Out{in[i], float((ts[3 + 2 * i] - ts[0]) * tick_ms), float((ts[4 + 2 * i] - ts[3 + 2 * i]) * tick_ms)};
    });
    const Frame& now = live.frames[(live.head.load(std::memory_order_relaxed) - 1) % live.frame_cap];
    if (!spike) return void(normal[normal_n++ % kBaseline] = now);
    // The normal frames before it not archived yet (their records are still in the live ring: written after the last
    // spike's, at most kBaseline frames back), then the spike.
    const auto copy_out = [&](const Frame& f) { info.spikes.Put(f, [&](u32 i) { return live.recs[(f.rec_at + i) % live.rec_cap]; }); };
    for (u64 i = normal_n > kBaseline ? normal_n - kBaseline : 0; i < normal_n; ++i)
        if (const Frame& f = normal[i % kBaseline]; f.seq > archived && live.rec_head.load(std::memory_order_relaxed) - f.rec_at <= live.rec_cap) copy_out(f);
    copy_out(now), archived = now.seq;
    info.spike_count.fetch_add(1, std::memory_order_relaxed);
}
} // namespace Gow3::LiveGpuProf

#ifdef _WIN32
#define GOW3_EXPORT extern "C" __declspec(dllexport)
#else
#define GOW3_EXPORT extern "C" __attribute__((visibility("default")))
#endif

GOW3_EXPORT int gow3_particle_half(int mode) {
    using namespace Gow3::LiveGpuProf;
    if (mode == 0) return EffectiveParticleMode(particle_mode.fetch_and(~1, std::memory_order_relaxed));
    if (mode == 1) return EffectiveParticleMode(particle_mode.fetch_or(1, std::memory_order_relaxed));
    if (mode == 2) return EffectiveParticleMode(particle_mode.fetch_or(2, std::memory_order_relaxed));
    if (mode == 3) return EffectiveParticleMode(particle_mode.fetch_and(~2, std::memory_order_relaxed));
    return ParticleMode();
}

// The tools' entry: level < 0, k <= 0, min_ms < 0 keep the current value. Returns the Info.
GOW3_EXPORT const void* gow3_gpuprof_set(s32 level, float k, float min_ms) {
    using namespace Gow3::LiveGpuProf;
    if (level >= 0) SetLevel(std::min(level, 2));
    if (k > 0) info.k.store(k, std::memory_order_relaxed);
    if (min_ms >= 0) info.min_ms.store(min_ms, std::memory_order_relaxed);
    return &info;
}
