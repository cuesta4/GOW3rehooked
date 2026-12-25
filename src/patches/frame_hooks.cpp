// SPDX-License-Identifier: GPL-2.0-or-later
#include "patches/hooks_internal.h"
#include "debug/latency_probe.h"
#include "debug/live_boom.h"
#include "debug/live_frame.h"
#include "gpu/device.h"
#include "gpu/dlaa_state.h"
#include "gpu/gpu_thread.h"
#include "main/host.h"
#include "orbis/core/memory.h"
#include "orbis/internals/kernel/time.h"
#include "orbis/internals/videoout/video_out.h"
#include "patches/cut_content.h"
#include "patches/prompt_models.h"
#include "present/presenter.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <format>
#include <immintrin.h>
#include <stdexcept>
#include <thread>
#ifdef _WIN32
#include <windows.h>
#include <evntprov.h>
#pragma comment(lib, "advapi32.lib")
#endif

namespace Gow3::Hooks {
namespace {
float configured_frame_rate;

using InputUpdate = void(PS4_SYSV_ABI*)();
InputUpdate original_input_update;
void PS4_SYSV_ABI UpdateInput() {
    const auto start = std::chrono::steady_clock::now();
    Presenter::BeforeInput();
    const auto slept = std::chrono::steady_clock::now() - start;
    GpuThread::ExcludeFromCost(slept);
    LatencyProbe::Trace('Z', slept.count());
    LatencyProbe::Input();
    original_input_update();
}
// FUN_011ea670, the frame loop: its early step (011F0F00, FlipArenas) waits via GpuThread::AwaitCopies before resetting
// arenas earlier submits drew.
// Each start is an ETW event (provider E5B7A118-EAA4-4971-BCA2-413393ACFA70, id 1, the frame number as u64) that
// tools\gow3.wprp records beside the WPR CPU profile; etlprof counts frames with it. Nearly free while no session listens.
using FrameLoop = void(PS4_SYSV_ABI*)(u32);
FrameLoop original_frame_loop;
#ifdef _WIN32
REGHANDLE frame_events;
constexpr GUID kFrameProvider{0xe5b7a118, 0xeaa4, 0x4971, {0xbc, 0xa2, 0x41, 0x33, 0x93, 0xac, 0xfa, 0x70}};
constexpr EVENT_DESCRIPTOR kFrameEvent{1, 0, 0, 4, 0, 0, 0};  // level 4: information
#endif
void HoldSlowMotionOnset();
void PS4_SYSV_ABI RunFrame(u32 mode) {
#ifdef _WIN32
    static u64 frame;
    if (++frame; EventEnabled(frame_events, &kFrameEvent)) {
        EVENT_DATA_DESCRIPTOR data;
        EventDataDescCreate(&data, &frame, sizeof(frame));
        EventWrite(frame_events, &kFrameEvent, 1, &data);
    }
#endif
    GpuThread::AwaitQueue();
    HoldSlowMotionOnset();
    GuardPlayerStalls();
    PromptModels::Update();
    CutContent::Update();
    original_frame_loop(mode);
}

// 011F0F00 starts each pass on the other half of the double arena (02A78060/68, index 02A7805C) and resets it and the 1 MB
// arena (02A78070) with 011AABA0. Every user allocates from table[index] (57 sites, all through 011AABE0, none from the other
// half); 011F0FD0 tries the small one first. A pass's submit (011F09F0) draws both halves and its small arena, so the next
// pass would reset recently submitted memory. With spare pairs, each reset takes the oldest resting pair and lets the
// displaced pair rest for one or two passes. FlipArenas waits right before the reset (GpuThread::AwaitCopies), so the frame
// work before 011F0F00 overlaps the copy, for copies old enough for the reset to reuse their arenas.
u64 spare_arenas[2][2]{};  // FIFO of resting pairs: {half, 1 MB arena} (game main thread)
u32 MapSpareArenas() {
    constexpr u64 kHalf = 0xf80000, kSmall = 0x100000, kDescs = 0x10000;  // sizes as 011F0DF0
    const auto pd = Vulkan::Get().physical;
    const u32 want = (pd && Gpu::IsCompactMemory(pd)) ? 1u : 2u;
    const auto init = Guest<void(PS4_SYSV_ABI*)(u64, u64, u32)>(0x1aab70);
    for (u32 n = want; n >= 1; --n) {
        const u64 kSize = kDescs + n * (kHalf + kSmall);
        void* block = nullptr;
        if (Core::Memory::Instance()->MapMemory(&block, 0, kSize, Core::MemoryProt::CpuReadWrite | Core::MemoryProt::GpuReadWrite,
                                                Core::MemoryMapFlags::NoFlags, Core::VMAType::System, "gow3 spare arenas") == 0) {
            const u64 b = reinterpret_cast<u64>(block);
            if (b + kSize <= (32ull << 30)) {
                for (u32 k = 0; k < n; ++k) {
                    const u64 d = b + k * 0x100ull, mem = b + kDescs + k * (kHalf + kSmall);
                    init(d, mem, kHalf), init(d + 0x80, mem + kHalf, kSmall);
                    spare_arenas[k][0] = d, spare_arenas[k][1] = d + 0x80;
                }
                Log(std::format("Frame arenas: {} spare pair(s) at {:#x}; the frame loop no longer waits for the last submit's copy", n, b));
                return n;
            }
            Core::Memory::Instance()->UnmapMemory(b, kSize);
        }
    }
    Log("Frame arenas: no guest memory for the spares; each pass waits for the last submit's copy");
    return 0;
}
void PS4_SYSV_ABI FlipArenas() {
    static const u32 spares = MapSpareArenas();
    auto& index = *Guest<s32*>(0x1a7805c);
    auto* const table = Guest<u64*>(0x1a78060);  // the halves, then the 1 MB arena
    auto* const stats = Guest<s32*>(0x1a78078);  // used and peak of the half and the small arena reset; 011F0FD0's overflow, peak
    // Descriptor {u32 front, u32 back, u64 base, u64 end}: 011AAC40 (capacity) minus 011AAC30 (free).
    const auto used = [](u64 a) {
        const auto* d = reinterpret_cast<const u32*>(a);
        return s32(*reinterpret_cast<const u64*>(a + 16) - *reinterpret_cast<const u64*>(a + 8)) - s32(d[1] - d[0]);
    };
    index = 1 - index;
    stats[0] = used(table[index]), stats[1] = std::max(stats[1], stats[0]);
    stats[2] = used(table[2]), stats[3] = std::max(stats[3], stats[2]);
    stats[5] = std::max(stats[5], stats[4]), stats[4] = 0;
    if (spares == 1) {
        std::swap(table[index], spare_arenas[0][0]), std::swap(table[2], spare_arenas[0][1]);
        GpuThread::SetSpareArenas(spare_arenas[0][0], spare_arenas[0][1]);
    } else if (spares == 2) {
        const u64 old_h = table[index], old_s = table[2];
        table[index] = spare_arenas[0][0], table[2] = spare_arenas[0][1];
        spare_arenas[0][0] = spare_arenas[1][0], spare_arenas[0][1] = spare_arenas[1][1];
        spare_arenas[1][0] = old_h, spare_arenas[1][1] = old_s;
        GpuThread::SetSpareArenas(spare_arenas[0][0], spare_arenas[0][1], spare_arenas[1][0], spare_arenas[1][1]);
    }
    GpuThread::AwaitCopies();
    if (LiveBoom::Wanted(LiveBoom::kRaceGuard)) LiveBoom::BeforeArenaReset(table[index], table[2]);
    const auto reset = Guest<void(PS4_SYSV_ABI*)(u64)>(0x1aaba0);
    reset(table[2]), reset(table[index]);
}

// The main camera is shared by the depth and opaque passes. Jitter its projection so passes that
// use its inverse agree with rasterization and fullscreen draws keep the game's viewport.
using CameraFn = void(PS4_SYSV_ABI*)(u64);
CameraFn original_finalize_camera, original_build_projection;
struct CameraJitter {
    float x{}, y{};
};
thread_local u64 dlaa_camera;
thread_local struct {
    u64 camera{};
    u32 frame{};
    CameraJitter offset;
} applied_jitter;
float dlaa_width, dlaa_height;
u32 dlaa_phases = 32;  // Halton sequence length in render frames
constexpr u64 kGuestRenderFrame = 0x1a78024;

float Halton(u32 index, u32 base) {
    float factor = 1.0f, sample = 0.0f;
    while (index) factor /= float(base), sample += factor * float(index % base), index /= base;
    return sample;
}

void TranslateClip(float* matrix, CameraJitter offset) {
    for (int i = 0; i < 16; i += 4) {
        matrix[i] += offset.x * matrix[i + 3];
        matrix[i + 1] += offset.y * matrix[i + 3];
    }
}

void PublishCameraSnapshot(u64 camera, u32 frame) {
    if (!camera) return;
    thread_local u32 published_frame = ~0u;
    thread_local u64 last_camera = 0;
    thread_local float last_cur[16]{};
    thread_local CameraJitter last_jitter;
    if (published_frame == frame) return;
    published_frame = frame;
    const auto* cur = reinterpret_cast<const float*>(camera + 0x40);
    const auto* prev = reinterpret_cast<const float*>(camera + 0x200);
    const bool jitter_applied = applied_jitter.camera == camera && applied_jitter.frame == frame;
    const CameraJitter jitter = jitter_applied ? applied_jitter.offset : CameraJitter{};
    DlaaCapture::Snapshot snapshot;
    const auto* projection = reinterpret_cast<const float*>(camera + 0xc0);
    snapshot.projection_y = projection[5], snapshot.projection_z = projection[10];
    snapshot.projection_w = projection[11], snapshot.projection_offset = projection[14];
    std::memcpy(snapshot.cur, cur, sizeof(snapshot.cur));
    std::memcpy(snapshot.jittered, cur, sizeof(snapshot.jittered));
    std::memcpy(snapshot.prev, prev, sizeof(snapshot.prev));
    TranslateClip(snapshot.cur, {-jitter.x, -jitter.y});
    if (std::memcmp(prev, last_cur, sizeof(last_cur)) == 0) {
        TranslateClip(snapshot.prev, {-last_jitter.x, -last_jitter.y});
        snapshot.prev_jitter_x = last_jitter.x;
        snapshot.prev_jitter_y = last_jitter.y;
    } else if (camera == last_camera && *Guest<const u8*>(0x14fa970) != 0) {
        // When the game freezes camera history rotation (DAT_024fa970 != 0), keep our own previous unjittered matrix
        // so paused 3D scenes (e.g. Power Up menu) do not reset DLSS/DLAA history every frame.
        std::memcpy(snapshot.prev, last_cur, sizeof(snapshot.prev));
        TranslateClip(snapshot.prev, {-last_jitter.x, -last_jitter.y});
        snapshot.prev_jitter_x = last_jitter.x;
        snapshot.prev_jitter_y = last_jitter.y;
    }
    snapshot.jitter_x = jitter.x;
    snapshot.jitter_y = jitter.y;
    last_camera = camera;
    std::memcpy(last_cur, cur, sizeof(last_cur));
    last_jitter = jitter;
    DlaaCapture::Publish(snapshot);
}

void PS4_SYSV_ABI OnFinalizeCamera(u64 camera) {
    const u64 caller = Caller(__builtin_return_address(0));
    if (caller == 0x0116cc45 || caller == 0x0120db59 || caller == 0x0120dc43) dlaa_camera = camera;
    original_finalize_camera(camera);
    if (camera && camera == dlaa_camera) PublishCameraSnapshot(camera, *Guest<const u32*>(kGuestRenderFrame));
}

void PS4_SYSV_ABI OnBuildProjection(u64 camera) {
    original_build_projection(camera);
    if (camera != dlaa_camera) return;
    applied_jitter = {camera, *Guest<const u32*>(kGuestRenderFrame), {}};
    if (!DlaaCapture::jitter_ready.load(std::memory_order_relaxed)) return;
    const u32 sample = (applied_jitter.frame % dlaa_phases) + 1;
    const CameraJitter jitter{2.0f * (Halton(sample, 2) - 0.5f) / dlaa_width,
                              -2.0f * (Halton(sample, 3) - 0.5f) / dlaa_height};
    applied_jitter.offset = jitter;
    auto* projection = reinterpret_cast<float*>(camera + 0xc0);
    auto* inverse = reinterpret_cast<float*>(camera + 0x1c0);
    TranslateClip(projection, jitter);
    // P' = T * P, so inv(P') = inv(P) * inv(T), changing only its last column.
    for (int i = 0; i < 4; ++i)
        inverse[12 + i] -= jitter.x * inverse[i] + jitter.y * inverse[4 + i];
}

// PrepareMotionVectorResolve has both camera matrices after rotating its history. Match the raw
// previous matrix before removing its jitter so a camera cut can invalidate the DLAA history.
using PrepareMotionFn = void(PS4_SYSV_ABI*)(u64, u64);
PrepareMotionFn original_prepare_motion;
void PS4_SYSV_ABI OnPrepareMotion(u64 resolve, u64 camera) {
    dlaa_camera = camera;
    original_prepare_motion(resolve, camera);
    PublishCameraSnapshot(camera, *Guest<const u32*>(kGuestRenderFrame));
}

// 011A5840 (a worker takes a job and returns its node) and 011A5D00 (enqueue) guard the job queue with a bare
// `lock cmpxchg` loop on DAT_024ba6e0, and allocators/workers elsewhere use the same pattern or empty flag spin loops.
// On the console each of these threads owns a core; here the holder can lose its CPU and the others spin until it runs
// again. The loops call these instead: pause between tries and, every ~16 us still held, hand the CPU to whatever is ready.
inline void YieldSpin() {
#ifdef _WIN32
    if (!SwitchToThread()) Sleep(0);
#else
    std::this_thread::yield();
#endif
}

void PS4_SYSV_ABI LockSpin64(u64* raw) {
    const std::atomic_ref lock(*raw);
    for (u64 start = __rdtsc();;) {
        if (u64 free = 0; !lock.load(std::memory_order_relaxed) && lock.compare_exchange_strong(free, 1)) return;
        _mm_pause();
        if (__rdtsc() - start > 0x10000) YieldSpin(), start = __rdtsc();
    }
}

void PS4_SYSV_ABI LockJobQueue() { LockSpin64(Guest<u64*>(0x14ba6e0)); }

void PS4_SYSV_ABI WaitSpinFlag(const std::atomic<s32>* flag, u32 want_nonzero) {
    for (u64 start = __rdtsc(); (flag->load(std::memory_order_relaxed) != 0) != (want_nonzero != 0);) {
        _mm_pause();
        if (__rdtsc() - start > 0x10000) YieldSpin(), start = __rdtsc();
    }
}

void PS4_SYSV_ABI WaitJobs(const std::atomic<s32>* pending) { WaitSpinFlag(pending, 0); }

// 011A1430 (`eop_thread`) writes the flipped buffer index to *(DAT_024B92F0 + 0x28), freeing the GPU thread's WAIT_REG_MEM.
// Notify it immediately instead of waiting for its sleep poll interval.
void* PS4_SYSV_ABI OnFlipLabelDone(s32 index) {
    auto* const label = reinterpret_cast<s64*>(*Guest<u64*>(0x14b92f0) + 0x28);
    std::atomic_ref(*label).store(s64(index), std::memory_order_release);
    GpuThread::NotifyWaitRegMem(reinterpret_cast<u64>(label));
    return *Guest<void**>(0x14ba5f0);
}

void AddSpinPatches(Core::Module& eboot, std::vector<MemoryPatch>& patches) {
    void* page{};
    if (eboot.memory->MapMemory(&page, guest_base, 0x4000, Core::MemoryProt::CpuReadWrite, Core::MemoryMapFlags::NoFlags,
                                Core::VMAType::System, "gow3 spin waits"))
        throw std::runtime_error("Map spin wait stubs");
    auto* const base = static_cast<u8*>(page);
    size_t at = 0;
    auto push = [&](std::span<const u8> b) {
        std::memcpy(base + at, b.data(), b.size());
        at += b.size();
    };
    auto push_u64 = [&](u64 v) {
        std::memcpy(base + at, &v, sizeof(v));
        at += sizeof(v);
    };
    auto rel32 = [](uintptr_t end, uintptr_t target) {
        const auto d = s64(target) - s64(end);
        if (!std::in_range<s32>(d)) throw std::runtime_error("Spin wait stub out of rel32 range");
        return s32(d);
    };
    auto emit_slow = [&](uintptr_t target) {
        const u8* const entry = base + at;
        constexpr u8 pro[]{0x55, 0x48, 0x89, 0xe5, 0x50, 0x51, 0x52, 0x41, 0x50, 0x41, 0x51, 0x41, 0x52, 0x41, 0x53, 0x48,
                           0x83, 0xe4, 0xf0, 0x48, 0x81, 0xec, 0x00, 0x01, 0x00, 0x00};
        push(pro);
        auto xmm_op = [&](u8 opcode) {
            for (u32 k = 0; k < 16; ++k) {
                const u8 reg = u8(k & 7);
                const u32 off = k * 16;
                if (k >= 8) base[at++] = 0x44;
                base[at++] = 0x0f, base[at++] = opcode;
                if (off == 0) base[at++] = u8((reg << 3) | 4), base[at++] = 0x24;
                else if (off < 128) base[at++] = u8(0x40 | (reg << 3) | 4), base[at++] = 0x24, base[at++] = u8(off);
                else base[at++] = u8(0x80 | (reg << 3) | 4), base[at++] = 0x24, std::memcpy(base + at, &off, 4), at += 4;
            }
        };
        xmm_op(0x29);  // movaps [rsp + k*16], xmmk
        base[at++] = 0x48, base[at++] = 0xb8, push_u64(target), base[at++] = 0xff, base[at++] = 0xd0;
        xmm_op(0x28);  // movaps xmmk, [rsp + k*16]
        constexpr u8 epi[]{0x48, 0x8d, 0x65, 0xc8, 0x41, 0x5b, 0x41, 0x5a, 0x41, 0x59, 0x41, 0x58, 0x5a, 0x59, 0x58, 0x5d, 0xc3};
        push(epi);
        return reinterpret_cast<uintptr_t>(entry);
    };
    const uintptr_t slow_wait = emit_slow(reinterpret_cast<uintptr_t>(&WaitSpinFlag));
    const uintptr_t slow_lock = emit_slow(reinterpret_cast<uintptr_t>(&LockSpin64));

    auto patch_call = [&](u64 rva, std::vector<u8> orig, uintptr_t stub) {
        std::vector<u8> rep(orig.size(), 0x90);
        const s32 rel = rel32(guest_base + rva + 5, stub);
        rep[0] = 0xe8, std::memcpy(rep.data() + 1, &rel, sizeof(rel));
        patches.push_back({rva, std::move(orig), std::move(rep)});
    };

    // 7 fast-check entry stubs for the 21 worker-completion spin loops: stay in native code when already signaled.
    struct WaitForm {
        std::vector<u8> cmp, load_rdi;
        u8 jcc;
        bool want_nz;
    };
    const WaitForm wait_forms[]{
        {{0x41, 0x83, 0x7e, 0x0c, 0x00}, {0x49, 0x8d, 0x7e, 0x0c}, 0x75, true},        // 0: [r14+0xc] != 0
        {{0x41, 0x83, 0x7c, 0x24, 0x0c, 0x00}, {0x49, 0x8d, 0x7c, 0x24, 0x0c}, 0x75, true},  // 1: [r12+0xc] != 0
        {{0x83, 0x3b, 0x00}, {0x48, 0x89, 0xdf}, 0x75, true},                          // 2: [rbx] != 0
        {{0x41, 0x83, 0x7d, 0x00, 0x00}, {0x4c, 0x89, 0xef}, 0x75, true},              // 3: [r13] != 0
        {{0x41, 0x83, 0x3f, 0x00}, {0x4c, 0x89, 0xff}, 0x75, true},                    // 4: [r15] != 0
        {{0x41, 0x83, 0x3f, 0x00}, {0x4c, 0x89, 0xff}, 0x74, false},                   // 5: [r15] == 0
        {{0x41, 0x83, 0x3e, 0x00}, {0x4c, 0x89, 0xf7}, 0x74, false},                   // 6: [r14] == 0
    };
    uintptr_t wait_stubs[std::size(wait_forms)]{};
    for (size_t k = 0; k < std::size(wait_forms); ++k) {
        wait_stubs[k] = reinterpret_cast<uintptr_t>(base + at);
        const auto& f = wait_forms[k];
        const u8 slow_len = u8(2 + f.load_rdi.size() + (f.want_nz ? 5 : 2) + 7);
        push(f.cmp);
        base[at++] = f.jcc, base[at++] = slow_len;
        base[at++] = 0x57, base[at++] = 0x56;  // push rdi; push rsi
        push(f.load_rdi);
        if (f.want_nz) push(std::initializer_list<u8>{0xbe, 1, 0, 0, 0});
        else push(std::initializer_list<u8>{0x31, 0xf6});
        const s32 rel = rel32(reinterpret_cast<uintptr_t>(base + at + 5), slow_wait);
        base[at++] = 0xe8, std::memcpy(base + at, &rel, sizeof(rel)), at += 4;
        base[at++] = 0x5e, base[at++] = 0x5f, base[at++] = 0xc3;  // pop rsi; pop rdi; ret
    }
    struct WaitSite {
        u64 rva;
        std::vector<u8> orig;
        size_t form;
    };
    const WaitSite wait_sites[]{
        {0x166130, {0x41, 0x83, 0x7e, 0x0c, 0x00, 0x74, 0xf9}, 0},
        {0x19b650, {0x41, 0x83, 0x7e, 0x0c, 0x00, 0x74, 0xf9}, 0},
        {0x19c1b0, {0x41, 0x83, 0x7e, 0x0c, 0x00, 0x74, 0xf9}, 0},
        {0x1bda60, {0x41, 0x83, 0x7e, 0x0c, 0x00, 0x74, 0xf9}, 0},
        {0x1c33f0, {0x41, 0x83, 0x7e, 0x0c, 0x00, 0x74, 0xf9}, 0},
        {0x1c3c20, {0x41, 0x83, 0x7c, 0x24, 0x0c, 0x00, 0x74, 0xf8}, 1},
        {0x1c3fd0, {0x41, 0x83, 0x7c, 0x24, 0x0c, 0x00, 0x74, 0xf8}, 1},
        {0x2c62a0, {0x83, 0x3b, 0x00, 0x74, 0xfb}, 2},
        {0x2c62b0, {0x41, 0x83, 0x3f, 0x00, 0x75, 0xfa}, 5},
        {0x2c89e0, {0x41, 0x83, 0x3e, 0x00, 0x75, 0xfa}, 6},
        {0x2c8be0, {0x41, 0x83, 0x3f, 0x00, 0x74, 0xfa}, 4},
        {0x2d47e0, {0x83, 0x3b, 0x00, 0x74, 0xfb}, 2},
        {0x2d47f0, {0x41, 0x83, 0x3f, 0x00, 0x75, 0xfa}, 5},
        {0x2d88f0, {0x41, 0x83, 0x7d, 0x00, 0x00, 0x74, 0xf9}, 3},
        {0x2d8900, {0x41, 0x83, 0x3f, 0x00, 0x75, 0xfa}, 5},
        {0x2d93f0, {0x83, 0x3b, 0x00, 0x74, 0xfb}, 2},
        {0x2d9400, {0x41, 0x83, 0x3f, 0x00, 0x75, 0xfa}, 5},
        {0x2d9550, {0x83, 0x3b, 0x00, 0x74, 0xfb}, 2},
        {0x2d9560, {0x41, 0x83, 0x3f, 0x00, 0x75, 0xfa}, 5},
        {0x2d96b0, {0x83, 0x3b, 0x00, 0x74, 0xfb}, 2},
        {0x2d96c0, {0x41, 0x83, 0x3f, 0x00, 0x75, 0xfa}, 5},
    };
    for (const auto& s : wait_sites) patch_call(s.rva, s.orig, wait_stubs[s.form]);

    // 8 heap/allocator spinlocks: uncontended fast path executes `lock cmpxchg` inline without touching XMM/stack.
    struct LockSite {
        u64 rva;
        std::vector<u8> orig, load_rdi;
    };
    const LockSite lock_sites[]{
        {0x18cf80, {0x31, 0xc0, 0xf0, 0x48, 0x0f, 0xb1, 0x11, 0x48, 0x85, 0xc0, 0x75, 0xf4}, {0x48, 0x89, 0xcf}},
        {0x18dac0, {0x31, 0xc0, 0xf0, 0x49, 0x0f, 0xb1, 0x0a, 0x48, 0x85, 0xc0, 0x75, 0xf4}, {0x4c, 0x89, 0xd7}},
        {0x18dc80, {0x31, 0xc0, 0xf0, 0x48, 0x0f, 0xb1, 0x0b, 0x48, 0x85, 0xc0, 0x75, 0xf4}, {0x48, 0x89, 0xdf}},
        {0x18dda0, {0x31, 0xc0, 0xf0, 0x48, 0x0f, 0xb1, 0x11, 0x48, 0x85, 0xc0, 0x75, 0xf4}, {0x48, 0x89, 0xcf}},
        {0x18de80, {0x31, 0xc0, 0xf0, 0x49, 0x0f, 0xb1, 0x3b, 0x48, 0x85, 0xc0, 0x75, 0xf4}, {0x4c, 0x89, 0xdf}},
        {0x18e180, {0x31, 0xc0, 0xf0, 0x49, 0x0f, 0xb1, 0x10, 0x48, 0x85, 0xc0, 0x75, 0xf4}, {0x4c, 0x89, 0xc7}},
        {0x18e9a0, {0x31, 0xc0, 0xf0, 0x48, 0x0f, 0xb1, 0x19, 0x48, 0x85, 0xc0, 0x75, 0xf4}, {0x48, 0x89, 0xcf}},
        {0x18eb60, {0x31, 0xc0, 0xf0, 0x49, 0x0f, 0xb1, 0x09, 0x48, 0x85, 0xc0, 0x75, 0xf4}, {0x4c, 0x89, 0xcf}},
    };
    for (const auto& s : lock_sites) {
        const uintptr_t stub = reinterpret_cast<uintptr_t>(base + at);
        push(std::span(s.orig).first(7));
        base[at++] = 0x74, base[at++] = u8(2 + s.load_rdi.size() + 5 + 4);
        // push rdi; push rsi: scratch to LockSpin64 (SysV, keeps 1 in esi) and live past 7 of the 8 sites (0118DD90's node).
        base[at++] = 0x57, base[at++] = 0x56;
        push(s.load_rdi);
        const s32 rel = rel32(reinterpret_cast<uintptr_t>(base + at + 5), slow_lock);
        base[at++] = 0xe8, std::memcpy(base + at, &rel, sizeof(rel)), at += 4;
        base[at++] = 0x5e, base[at++] = 0x5f, base[at++] = 0x31, base[at++] = 0xc0, base[at++] = 0xc3;  // pop rsi; pop rdi; xor eax, eax; ret
        patch_call(s.rva, s.orig, stub);
    }
    if (eboot.memory->Protect(reinterpret_cast<uintptr_t>(page), 0x4000, Core::MemoryProt::CpuRead | Core::MemoryProt::CpuExec))
        throw std::runtime_error("Protect spin wait stubs");
}

// Motion sounds compare per-frame movement with cutoffs authored for 59.94 Hz; above it they never start (#9).
struct MotionSoundOperands {
    float cutoff;                             // 0.01 scaled to the frame's gameplay step
    alignas(16) float displacement_scale[4];  // the actor's displacement scaled to its 59.94 Hz share
};
MotionSoundOperands* motion_sound;

void UpdateMotionSound() {
    if (!motion_sound) return;
    constexpr float reference_rate = GameFrameRate(60);
    const float gameplay_dt = *Guest<const float*>(0x3cdcb0), frame_dt = *Guest<const float*>(0x3cdca0);
    motion_sound->cutoff = gameplay_dt > 0.f ? 0.01f * gameplay_dt * reference_rate : 0.01f;
    std::fill_n(motion_sound->displacement_scale, 4, frame_dt > 0.f ? 1.f / (frame_dt * reference_rate) : 1.f);
}

// 011EFE10: the timing globals at the configured rate, without overwriting the 59.94 Hz constant.
void PS4_SYSV_ABI SetFrameRate(float) {
    *Guest<float*>(0x3cdc80) = configured_frame_rate;
    *Guest<s32*>(0x1a77f30) = s32(std::lround(configured_frame_rate));
    const float delta = 1.f / configured_frame_rate;
    *Guest<float*>(0x3cdca0) = delta;
    std::fill_n(Guest<float*>(0x3cdcb0), 4, delta);
    UpdateMotionSound();
}

// 011EF9E0 floors elapsed time at one frame. Estimate the extra time at 59.94 Hz, independent of
// which frame starts a pair at 120 FPS (or a group of four/eight at 240/480). Below 60 FPS
// only a whole frame is observable. Each overlapping window contributes its per-frame share.
struct ReferenceStep {
    static constexpr float hz = GameFrameRate(60);
    double intervals[8]{}, sum{}, pending{}, speed{};
    unsigned next{}, count{};
    float rate{};

    // `vblank`: the guest vblank period the shortfall is measured against (the display's while the flips are locked to
    // it, e.g. 60.000 Hz), so frames a whole refresh long add nothing.
    float Extra(double elapsed, float fps, float period, float vblank) {
        const bool stalled = elapsed <= 0 || elapsed >= 4.0 / hz;
        if (rate != fps || stalled) *this = {};
        if (stalled) return 0;
        rate = fps;
        const unsigned n = std::clamp(unsigned(fps / hz + 0.5f), 1u, 8u);
        sum += elapsed - intervals[next];
        intervals[next] = elapsed;
        if (++next == n) next = 0;
        if (count < n) ++count;
        if (count < n) return 0;

        // Smooth the shortfall over two seconds, then filter the rate itself so a single
        // short interval cannot change the speed abruptly. Bound both the backlog and speed.
        constexpr double limit = 0.01, seconds = 2.0;
        pending = std::min(pending + std::max(0.0, double(vblank) - sum / n), seconds * limit);
        const double target = pending / seconds;
        pending -= target * period;
        speed += (target - speed) * (4.0 * period);
        return float(speed * period);
    }
};

// 011EF9E0: smooth the wall-clock step separately from the EBOOT's extra animation time.
// The game thread runs up to two frames ahead of the screen (the spare arenas), so a late frame the queue absorbs is still
// shown one vblank after the last, while its whole time as a step jumped the motion ahead (2.4 to 4 frames on one vblank,
// FPS steady: issue 128). Correct either sign of drift gradually inside the queue. Only a delay beyond the queue
// needs an immediate catch-up. Keep the remainder in seconds across movie frame rate switches (#194).
// The cap is the game's four 59.94 Hz frames (66.7 ms) at any rate: four frames of 479.52 Hz slowed the game below 120 FPS.
using FrameStepFn = void(PS4_SYSV_ABI*)();
FrameStepFn original_frame_step;
void PS4_SYSV_ABI StepFrame() {
    constexpr float kQueued = 2.f, kMaxCorrection = 0.01f, cap = 4.f / GameFrameRate(60);
    static const double seconds_per_tick = 1.0 / Libraries::Kernel::sceKernelGetTscFrequency();
    static double lead;  // wall time minus the smoothed step, before reference compensation
    static ReferenceStep reference;
    original_frame_step();
    // The variable step only: not the fixed step (02A77F50) or the averaged and doubled ones (02A77F34).
    if ((*Guest<const u32*>(0x3cdcc0) & 3) != 1 || *Guest<const s32*>(0x1a77f50) || *Guest<const s32*>(0x1a77f34)) {
        lead = 0;
        reference = {};
        LiveFrame::TakeResumeDt();  // a fixed step ignores the hold's
        return UpdateMotionSound();
    }
    const float rate = *Guest<const float*>(0x3cdc80);
    const float period = 1.f / rate;
    static float last_step = period;
    float step;
    // Released from a live-tool hold or stepped: the last running step (or frame step --dt), not the hold's wall time.
    if (const float given = LiveFrame::TakeResumeDt(); given >= 0.f) {
        step = given > 0.f ? std::min(given, cap) : last_step;
        lead = 0;
        reference = {};
    } else {
        const double elapsed = *Guest<const s64*>(0x1a77f40) * seconds_per_tick;
        lead += elapsed;
        // Correct in either direction with a 0.5 s time constant, up to 1% of a frame.
        const float correction = std::clamp(2.f * float(lead - period), -kMaxCorrection, kMaxCorrection);
        const float queued = kQueued * period;
        step = std::min(std::max(period * (1.f + correction), float(lead - queued)), cap);
        // Carry time left after the cap, but never replay an entire loading stall.
        lead = std::clamp(lead - step, -double(cap), double(queued));
        // The BSF clock (02A794E8) follows the audio stream. Don't carry its compensation into gameplay
        // even at 59.94 Hz, where the configured rate doesn't change across the transition.
        if (GpuThread::CinematicActive()) {
            reference = {};
        } else {
            // Charging the extra time to lead would make the queue controller cancel it.
            const s64 vblank = Libraries::VideoOut::GuestVblankPeriodNs();  // the guest rate's outside movies
            step = std::min(step + reference.Extra(elapsed, rate, period, vblank > 0 ? float(vblank * 1e-9) : period), cap);
        }
        last_step = step;
    }
    float& dt = *Guest<float*>(0x3cdca0);
    const float k = step / dt;  // the channels (013CDCB0) scale with the step
    dt = step;
    for (float& c : std::span(Guest<float*>(0x3cdcb0), 4)) c *= k;
    UpdateMotionSound();
}

void AddMotionSoundPatches(Core::Module& eboot, std::vector<MemoryPatch>& patches) {
    // The operands (first 16 KB) and the displacement stub (next 16 KB) within rel32 reach of the EBOOT.
    void* page{};
    if (eboot.memory->MapMemory(&page, guest_base, 0x8000, Core::MemoryProt::CpuReadWrite, Core::MemoryMapFlags::NoFlags,
                                Core::VMAType::System, "gow3 motion sound"))
        throw std::runtime_error("Map motion sound operands");
    motion_sound = static_cast<MotionSoundOperands*>(page);
    *motion_sound = {0.01f, {1.f, 1.f, 1.f, 1.f}};  // SetFrameRate supplies the delta before the first simulation step.
    const auto rel32 = [](uintptr_t end, const void* target) {
        const auto displacement = s64(reinterpret_cast<uintptr_t>(target)) - s64(end);
        if (!std::in_range<s32>(displacement)) throw std::runtime_error("Motion sound operand out of rel32 range");
        return s32(displacement);
    };
    // `vucomiss xmm, [0.01]` on the movement of the frame: the push/pull loop (01062810) and scrape (01062CD0), then
    // both start/stop pairs of the balance beam's loop (012B51C0, 012B5800).
    for (const auto& [rva, original] : std::initializer_list<std::pair<u64, std::vector<u8>>>{
             {0x62893, {0xc5, 0xf8, 0x2e, 0x0d, 0x29, 0x21, 0x29, 0x00}},
             {0x63032, {0xc5, 0xf8, 0x2e, 0x05, 0xaa, 0x19, 0x29, 0x00}},
             {0x2b539f, {0xc5, 0xf8, 0x2e, 0x05, 0xa5, 0xc0, 0x09, 0x00}},
             {0x2b5407, {0xc5, 0xf8, 0x2e, 0x05, 0x3d, 0xc0, 0x09, 0x00}},
             {0x2b58ad, {0xc5, 0xf8, 0x2e, 0x05, 0xab, 0xbb, 0x09, 0x00}},
             {0x2b5915, {0xc5, 0xf8, 0x2e, 0x05, 0x43, 0xbb, 0x09, 0x00}}}) {
        auto replacement = original;
        const s32 rel = rel32(guest_base + rva + original.size(), &motion_sound->cutoff);
        std::memcpy(replacement.data() + 4, &rel, sizeof(rel));
        patches.push_back({rva, original, std::move(replacement)});
    }
    // 0109E9FC, the actor's motion sounds (0109E820, the Gaia pillar's SND_PUSHPULL_LP): `vmovaps xmm0, [rdx+0x140]` loads
    // its displacement of the frame, whose length starts the loop above 0.02 and sets its intensity. It jumps to a copy
    // that scales it to its 59.94 Hz share and back.
    constexpr u64 load = 0x9e9fc;
    auto* const code = static_cast<u8*>(page) + 0x4000;
    const auto stub = reinterpret_cast<uintptr_t>(code);
    u8 scaled[]{0xc5, 0xf8, 0x28, 0x82, 0x40, 0x01, 0x00, 0x00,  // vmovaps xmm0, [rdx+0x140]
                0xc5, 0xf8, 0x59, 0x05, 0, 0, 0, 0,              // vmulps xmm0, xmm0, [displacement_scale]
                0xe9, 0, 0, 0, 0};                               // jmp 0109EA04
    const s32 scale = rel32(stub + 16, motion_sound->displacement_scale);
    const s32 back = rel32(stub + 21, reinterpret_cast<const void*>(guest_base + load + 8));
    std::memcpy(scaled + 12, &scale, sizeof(scale));
    std::memcpy(scaled + 17, &back, sizeof(back));
    std::memcpy(code, scaled, sizeof(scaled));
    if (eboot.memory->Protect(stub, 0x4000, Core::MemoryProt::CpuRead | Core::MemoryProt::CpuExec))
        throw std::runtime_error("Protect motion sound stub");
    std::vector<u8> jump{0xe9, 0, 0, 0, 0, 0x0f, 0x1f, 0x00};  // jmp stub; nop
    const s32 out = rel32(guest_base + load + 5, code);
    std::memcpy(jump.data() + 1, &out, sizeof(out));
    patches.push_back({load, {scaled, scaled + 8}, std::move(jump)});
}

// 011B0CD0 gives each shadow caster one direction, averaged over every loaded shadow light that touches its bounding sphere.
// A room merged into one large mesh also touches the suns of the neighboring level, which outweigh its own lights: their
// shadow covers the room until that level unloads (the far left pillar of Aphrodite's chamber lights up at once). A light of
// another level must reach the caster's center when a shadow light of the caster's own level touches it.
bool PS4_SYSV_ABI ShadowLightApplies(uintptr_t scene, uintptr_t caster, uintptr_t light, const float* sphere) {
    // The nodes of the scene (+0x28) hold a group id (+0x14), also in the headers of its objects, and its WAD (+0x28).
    const auto wad = [scene](u16 group) {
        auto node = *reinterpret_cast<const uintptr_t*>(scene + 0x28);
        while (node && *reinterpret_cast<const u32*>(node + 0x14) != group) node = *reinterpret_cast<const uintptr_t*>(node);
        return node ? *reinterpret_cast<const uintptr_t*>(node + 0x28) : 0;
    };
    const auto light_wad = [&](uintptr_t l) { return wad(*reinterpret_cast<const u16*>(l + 6)); };
    const auto own = wad(*reinterpret_cast<const u16*>(caster + 0x16));
    if (!own || light_wad(light) == own) return true;
    const auto reaches = [sphere](uintptr_t l, float margin) {
        const auto* const position = reinterpret_cast<const float*>(l + 0xf0);
        const float x = position[0] - sphere[0], y = position[1] - sphere[1], z = position[2] - sphere[2];
        const float radius = *reinterpret_cast<const float*>(l + 0x1b0) + margin;
        return x * x + y * y + z * z <= radius * radius;
    };
    if (reaches(light, 0)) return true;
    const u32 mask = *reinterpret_cast<const u32*>(caster + 0x1b0);
    const std::span lights(reinterpret_cast<const uintptr_t*>(scene + 0x2198), *reinterpret_cast<const u32*>(scene + 0x2194));
    return std::ranges::none_of(lights, [&](uintptr_t l) {
        return (*reinterpret_cast<const u32*>(l + 0x20c) & mask) && reaches(l, sphere[3]) && light_wad(l) == own;
    });
}

void AddShadowLightPatch(Core::Module& eboot, std::vector<MemoryPatch>& patches) {
    void* page{};
    if (eboot.memory->MapMemory(&page, guest_base, 0x4000, Core::MemoryProt::CpuReadWrite, Core::MemoryMapFlags::NoFlags,
                                Core::VMAType::System, "gow3 shadow lights"))
        throw std::runtime_error("Map shadow light stub");
    // 011B15D8, `test [r15+0x20c], ecx` (light and caster masks), then je to the next light: the stub returns the same flag.
    constexpr u64 site = 0x1b15d8;
    const std::vector<u8> test{0x41, 0x85, 0x8f, 0x0c, 0x02, 0x00, 0x00};
    u8 code[]{0x41, 0x85, 0x8f, 0x0c, 0x02, 0x00, 0x00,        // test [r15+0x20c], ecx
              0x74, 0x4a,                                      // je ret
              0x51, 0x52, 0x56, 0x41, 0x50, 0x41, 0x52,        // push rcx, rdx, rsi, r8, r10: live in the loop
              0x48, 0x83, 0xec, 0x20,                          // sub rsp, 0x20
              0xc5, 0xf8, 0x11, 0x1c, 0x24,                    // vmovups [rsp], xmm3: the caster's sphere
              0xc5, 0xf8, 0x11, 0x64, 0x24, 0x10,              // vmovups [rsp+0x10], xmm4
              0x48, 0x89, 0xd7,                                // mov rdi, rdx: the scene
              0x48, 0x8b, 0xb5, 0xe8, 0xfb, 0xff, 0xff,        // mov rsi, [rbp-0x418]: the caster
              0x4c, 0x89, 0xfa,                                // mov rdx, r15: the light
              0x48, 0x89, 0xe1,                                // mov rcx, rsp
              0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xd0,  // mov rax, ShadowLightApplies; call rax
              0xc5, 0xf8, 0x10, 0x1c, 0x24,                    // vmovups xmm3, [rsp]
              0xc5, 0xf8, 0x10, 0x64, 0x24, 0x10,              // vmovups xmm4, [rsp+0x10]
              0x48, 0x83, 0xc4, 0x20,                          // add rsp, 0x20
              0x41, 0x5a, 0x41, 0x58, 0x5e, 0x5a, 0x59,        // pop r10, r8, rsi, rdx, rcx
              0x84, 0xc0, 0xc3};                               // test al, al; ret
    constexpr size_t target = 49;
    static_assert(sizeof(code) == 9 + 0x4a + 1);
    const auto applies = reinterpret_cast<u64>(&ShadowLightApplies);
    std::memcpy(code + target, &applies, sizeof(applies));
    std::memcpy(page, code, sizeof(code));
    const auto stub = reinterpret_cast<uintptr_t>(page);
    if (eboot.memory->Protect(stub, 0x4000, Core::MemoryProt::CpuRead | Core::MemoryProt::CpuExec))
        throw std::runtime_error("Protect shadow light stub");
    const s64 out = s64(stub) - s64(guest_base + site + 5);
    if (!std::in_range<s32>(out)) throw std::runtime_error("Shadow light stub out of rel32 range");
    std::vector<u8> call{0xe8, 0, 0, 0, 0, 0x66, 0x90};  // call stub; nop
    std::memcpy(call.data() + 1, &out, 4);
    patches.push_back({site, test, std::move(call)});
}

// 011F3BB0, one step of the WAD loader per frame, stops after a tenth of the configured frame period: V-Sync below that rate
// left it 1% of the time (#209). Give it 12 ms a frame while the game loads a save or restarts (state 0144CBB0 is 3); the
// areas streamed during gameplay load in state 5 and keep the short step.
using LoaderStepFn = u64(PS4_SYSV_ABI*)();
LoaderStepFn original_loader_step;
u64 PS4_SYSV_ABI StepLoader() {
    using namespace std::chrono;
    const duration<float> step{0.1f / *Guest<const float*>(0x3cdc80)};
    const auto deadline = steady_clock::now() + 12ms;
    for (;;) {
        const auto start = steady_clock::now();
        const u64 loading = original_loader_step();
        const auto now = steady_clock::now();
        // A step that ends early waits for the disk.
        if (!u32(loading) || *Guest<const u32*>(0x44cbb0) != 3 || now - start < step || now >= deadline) return loading;
    }
}

// 010E7DF0: an animation event (FUN_010e1810 case 0x12) starts a slow motion, scale DAT_0144e9f4 for DAT_0144e9f8 s through
// DAT_013cdc8c, from the next frame. At 29.97 Hz the event's frame carried the animations up to 33 ms past it, so events
// authored just after it fired in the same frame: Hermes's leap starts a 1% slow motion ~17 ms of animation before its QTE.
// At 120 FPS the frame stops ~8 ms past it and the QTE waited for the 1% speed to cover the rest (its prompt showed after
// the 1.5 s slow motion). The slow motion now starts once the frames since its event add up to one 29.97 Hz frame; the
// held frames don't count in its duration.
void HoldSlowMotionOnset() {
    static float scale, hold, previous;
    static bool holding;
    float &left = *Guest<float*>(0x44e9f8), &target = *Guest<float*>(0x44e9f4);
    float &applied = *Guest<float*>(0x3cdc8c), &inverse = *Guest<float*>(0x3cdc9c);
    const float dt = *Guest<const float*>(0x3cdca0); // the frame that just ran
    if (holding) left += dt, hold -= dt;
    else if (previous <= 0 && left > 0 && target < 1) holding = true, hold = 1 / 29.97f - dt;
    previous = left;
    if (!holding) return;
    if (target < 1) scale = target; // its scale, or a new event's
    holding = hold > dt / 2;
    target = holding ? 1 : scale, applied = std::max(target, 0.001f), inverse = 1 / applied;
}

// fxGodRays reads its occlusion query blocks (DAT_0146a8e8) during update (~0.94 ms), before the GPU finishes frame
// N-2, while rendering consumes the count later (~1.90 ms). Right before rendering, recount each light from its block
// once the renderer wrote it (begin 1, vk_gpu.h SetQueries), or keep the last known count per light ID while unwritten.
using GodRaysUpdateFn = void(PS4_SYSV_ABI*)(u64, u64, u64);
GodRaysUpdateFn original_godrays_update;
using GodRaysRenderFn = u64(PS4_SYSV_ABI*)(u64, u64);
GodRaysRenderFn original_godrays_render;
u32 godray_slot = 0, godray_prev_count = 0;
u8 godray_prev_ids[32][16]{};
struct RayCache {
    u64 lo;
    u16 hi;
    u32 count;
};
std::vector<RayCache> ray_cache;

void PS4_SYSV_ABI OnGodRaysUpdate(u64 a0, u64 a1, u64 a2) {
    godray_slot = (1u - *Guest<const u32*>(0x3cd788)) & 1u;
    godray_prev_count = std::min(Guest<const u32*>(0x46a8f0)[godray_slot], 32u);
    if (godray_prev_count)
        std::memcpy(godray_prev_ids, Guest<const u8*>(0x46a900) + godray_slot * 32u * 16u, godray_prev_count * 16u);
    original_godrays_update(a0, a1, a2);
}

u64 PS4_SYSV_ABI OnGodRaysRender(u64 param_1, u64 param_2) {
    if (param_2 == 0) {
        if (u8* node = *Guest<u8**>(0x46a8d0)) {
            const u64* blocks = *Guest<const u64* const*>(0x46a8e8);
            for (u8* cur = node; cur && blocks; cur = *reinterpret_cast<u8**>(cur + 0x58)) {
                const u64 id_lo = *reinterpret_cast<const u64*>(cur + 0x40);
                const u16 id_hi = *reinterpret_cast<const u16*>(cur + 0x48);
                for (u32 idx = 0; idx < godray_prev_count; ++idx) {
                    u64 prev_lo{};
                    u16 prev_hi{};
                    std::memcpy(&prev_lo, godray_prev_ids[idx], sizeof(prev_lo));
                    std::memcpy(&prev_hi, godray_prev_ids[idx] + 8, sizeof(prev_hi));
                    if (id_lo != prev_lo || id_hi != prev_hi) continue;
                    const u64* q = blocks + (godray_slot * 32u + idx) * 16u;  // 8 {begin, end} pairs, as FUN_011a4ed0 sums
                    auto it = std::find_if(ray_cache.begin(), ray_cache.end(), [&](const RayCache& c) { return c.lo == id_lo && c.hi == id_hi; });
                    if (q[0] && q[1]) {
                        u64 count = 0;
                        for (u32 p = 0; p < 8; ++p) count += q[2 * p + 1] - q[2 * p];
                        if (it == ray_cache.end()) {
                            if (ray_cache.size() >= 64) ray_cache.erase(ray_cache.begin());
                            it = ray_cache.insert(ray_cache.end(), {id_lo, id_hi, 0});
                        }
                        it->count = u32(std::min<u64>(count, 0xFFFFu));
                    }
                    if (it != ray_cache.end()) *reinterpret_cast<u16*>(cur + 0x54) = u16(it->count);
                    break;
                }
            }
        }
    }
    return original_godrays_render(param_1, param_2);
}
} // namespace

void AddFrameHooks(Detours& detours, const Config& config) {
#ifdef _WIN32
    EventRegister(&kFrameProvider, nullptr, nullptr, &frame_events);
#endif
    configured_frame_rate = GameFrameRate(config.fps);
    constexpr u8 frame_loop[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x50, 0x41, 0x89, 0xfe, 0xe8, 0x1e, 0xf9, 0x0f, 0x00};
    original_frame_loop = reinterpret_cast<FrameLoop>(PrepareTrampoline(0x1ea670, frame_loop, 13));
    constexpr u8 frame_step[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x48, 0x83, 0xec, 0x10, 0xe8, 0xb0, 0xa5, 0x0f, 0x00};
    original_frame_step = reinterpret_cast<FrameStepFn>(PrepareTrampoline(0x1ef9e0, frame_step, 11));
    constexpr u8 loader_step[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x28};
    original_loader_step = reinterpret_cast<LoaderStepFn>(PrepareTrampoline(0x1f3bb0, loader_step));
    constexpr u8 godrays_update[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0x88, 0x00, 0x00, 0x00};
    original_godrays_update = reinterpret_cast<GodRaysUpdateFn>(PrepareTrampoline(0x168f00, godrays_update));
    constexpr u8 godrays_render[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x81, 0xec, 0x38, 0x02, 0x00, 0x00};
    original_godrays_render = reinterpret_cast<GodRaysRenderFn>(PrepareTrampoline(0x169870, godrays_render));
    detours.insert(detours.end(), {
        {0x1ef9e0, reinterpret_cast<const void*>(StepFrame)},
        {0x1ea670, reinterpret_cast<const void*>(RunFrame)},
        {0x1f0f00, reinterpret_cast<const void*>(FlipArenas)},
        {0x1efe10, reinterpret_cast<const void*>(SetFrameRate)},
        {0x1f3bb0, reinterpret_cast<const void*>(StepLoader)},
        {0x1a5e30, reinterpret_cast<const void*>(WaitJobs)},
        {0x168f00, reinterpret_cast<const void*>(OnGodRaysUpdate)},
        {0x169870, reinterpret_cast<const void*>(OnGodRaysRender)},
    });
    if (UsesTemporalAA(config)) {
        const auto [render_w, render_h] = RenderSize(config);
        dlaa_width = float(render_w);
        dlaa_height = float(render_h);
        const float ratio = float(Resolutions[config.resolution].width) / float(render_w);
        const float phases = 8.f * ratio * ratio;
        dlaa_phases = config.anti_aliasing == AntiAliasing::Fsr ? u32(phases) : std::max(32u, u32(std::ceil(phases)));
        constexpr u8 finalize_camera[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x53, 0x48, 0x89, 0xfb};
        constexpr u8 build_projection[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x48, 0x81, 0xec, 0xc8, 0x00, 0x00, 0x00};
        constexpr u8 prepare_motion[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53,
                                      0x48, 0x81, 0xec, 0x08, 0x01, 0x00, 0x00};
        original_finalize_camera = reinterpret_cast<CameraFn>(PrepareTrampoline(0x1cc470, finalize_camera));
        original_build_projection = reinterpret_cast<CameraFn>(PrepareTrampoline(0x1cbf10, build_projection));
        original_prepare_motion = reinterpret_cast<PrepareMotionFn>(PrepareTrampoline(0x16c030, prepare_motion));
        detours.emplace_back(0x1cc470, reinterpret_cast<const void*>(OnFinalizeCamera));
        detours.emplace_back(0x1cbf10, reinterpret_cast<const void*>(OnBuildProjection));
        detours.emplace_back(0x16c030, reinterpret_cast<const void*>(OnPrepareMotion));
    }
    if (config.nvidia_reflex || LatencyProbe::enabled) {
        constexpr u8 input[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x50};
        original_input_update = reinterpret_cast<InputUpdate>(PrepareTrampoline(0x1eec40, input));
        detours.emplace_back(0x1eec40, reinterpret_cast<const void*>(UpdateInput));
    }
}

void AddFramePatches(Core::Module& eboot, std::vector<MemoryPatch>& patches, const Config& config) {
    // SCR_RepeatPress (L2, R2 or both): consecutive frames can sample the same pressure mid-squeeze.
    // Start the cooldown only on falling pressure (jbe -> jb), or the rest of the squeeze is lost.
    patches.push_back({0x12b775, {0x0f, 0x86, 0xec, 0, 0, 0}, {0x0f, 0x82, 0xec, 0, 0, 0}});
    if (config.fps > 60) AddMotionSoundPatches(eboot, patches);
    AddShadowLightPatch(eboot, patches);
    // 011C3470 leaves models whose bones moved less than ~0.003 units since the last frame out of the VelocityPass: too little
    // to blur, but DLSS/DLAA/FSR need the vectors. Squared distance 1e-5 -> 0; moves that turn their blur off stay out.
    if (UsesTemporalAA(config)) patches.push_back({0x35bac4, {0xac, 0xc5, 0x27, 0x37}, {0, 0, 0, 0}});
    AddSpinPatches(eboot, patches);
    // 011A1430 (`eop_thread`) flip label store + wakeup for GpuThread::WaitRegMem.
    {
        std::vector<u8> call{0x89, 0xdf, 0x4c, 0x89, 0xe3, 0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xd0, 0x90, 0x90, 0x90, 0x90};
        const auto target = reinterpret_cast<u64>(&OnFlipLabelDone);
        std::memcpy(call.data() + 7, &target, sizeof(target));
        patches.push_back({0x1a14be,
                           {0x48, 0x63, 0xc3, 0x4c, 0x89, 0xe3, 0x49, 0x8b, 0x4d, 0x00, 0x48, 0x89, 0x41, 0x28, 0x48, 0x8b, 0x05, 0x1d, 0x91, 0x31, 0x01},
                           std::move(call)});
    }
    // The job queue's three spin loops ([mov ecx, 1;] xor eax, eax; lock cmpxchg [DAT_024ba6e0], rcx; test rax, rax; jnz),
    // each replaced whole by `mov rax, LockJobQueue; call rax`: only callee-saved registers are live past them.
    for (const auto& [rva, loop] : std::initializer_list<std::pair<u64, std::vector<u8>>>{
             {0x1a5910, {0x31, 0xc0, 0xf0, 0x48, 0x0f, 0xb1, 0x0d, 0xc5, 0x4d, 0x31, 0x01, 0x48, 0x85, 0xc0, 0x75, 0xf0}},
             {0x1a59d0, {0xb9, 0x01, 0x00, 0x00, 0x00, 0x31, 0xc0, 0xf0, 0x48, 0x0f, 0xb1, 0x0d, 0x00, 0x4d, 0x31, 0x01, 0x48, 0x85, 0xc0, 0x75, 0xeb}},
             {0x1a5d70, {0xb9, 0x01, 0x00, 0x00, 0x00, 0x31, 0xc0, 0xf0, 0x48, 0x0f, 0xb1, 0x0d, 0x60, 0x49, 0x31, 0x01, 0x48, 0x85, 0xc0, 0x75, 0xeb}}}) {
        std::vector<u8> call(loop.size(), 0x90);
        const auto target = reinterpret_cast<u64>(&LockJobQueue);
        call[0] = 0x48, call[1] = 0xb8, std::memcpy(call.data() + 2, &target, sizeof(target)), call[10] = 0xff, call[11] = 0xd0;
        patches.push_back({rva, loop, std::move(call)});
    }
    // 011A5DF6, the enqueue's tail: sceKernelSignalSema(workers, 1) ran inside the lock, so the worker it woke met the lock
    // held across a system call. The same instructions with the unlock first (displacements moved): a job's token only
    // comes later than the job, so a woken worker still finds one.
    patches.push_back({0x1a5df6,
                       {0x48, 0x8b, 0x3d, 0xeb, 0x48, 0x31, 0x01, 0xbe, 0x01, 0x00, 0x00, 0x00, 0xe8, 0xb9, 0x45, 0x14, 0x00,
                        0x31, 0xc0, 0x48, 0x87, 0x05, 0xd0, 0x48, 0x31, 0x01, 0xb0, 0x01},
                       {0x31, 0xc0, 0x48, 0x87, 0x05, 0xe1, 0x48, 0x31, 0x01, 0x48, 0x8b, 0x3d, 0xe2, 0x48, 0x31, 0x01,
                        0xbe, 0x01, 0x00, 0x00, 0x00, 0xe8, 0xb0, 0x45, 0x14, 0x00, 0xb0, 0x01}});
}
} // namespace Gow3::Hooks
