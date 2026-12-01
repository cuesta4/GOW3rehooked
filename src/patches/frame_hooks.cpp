// SPDX-License-Identifier: GPL-2.0-or-later
#include "patches/hooks_internal.h"
#include "debug/live_boom.h"
#include "gpu/device.h"
#include "gpu/gpu_thread.h"
#include "main/host.h"
#include "orbis/core/memory.h"
#include "orbis/internals/kernel/time.h"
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
void PS4_SYSV_ABI UpdateInput() { Presenter::BeforeInput(); original_input_update(); }
// FUN_011ea670, the frame loop: its first step (011F0F00, FlipArenas) resets arenas earlier submits drew (GpuThread::AwaitCopies).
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
    GpuThread::AwaitCopies();
    HoldSlowMotionOnset();
    GuardPushKickStall();
    PromptModels::Update();
    original_frame_loop(mode);
}

// 011F0F00 starts each pass on the other half of the double arena (02A78060/68, index 02A7805C) and resets it and the 1 MB
// arena (02A78070) with 011AABA0. Every user allocates from table[index] (57 sites, all through 011AABE0, none from the other
// half); 011F0FD0 tries the small one first. A pass's submit (011F09F0) draws both halves and its small arena, so the next
// pass would reset recently submitted memory. With spare pairs, each reset takes the oldest resting pair and lets the
// displaced pair rest for one or two passes. RunFrame waits for copies old enough for the next reset to reuse their arenas.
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
    if (LiveBoom::Wanted(LiveBoom::kRaceGuard)) LiveBoom::BeforeArenaReset(table[index], table[2]);
    const auto reset = Guest<void(PS4_SYSV_ABI*)(u64)>(0x1aaba0);
    reset(table[2]), reset(table[index]);
}

// 011A5840 (a worker takes a job and returns its node) and 011A5D00 (enqueue) guard the job queue with a bare
// `lock cmpxchg` loop on DAT_024ba6e0. On the console each of these threads owns a core; here the holder can lose its CPU
// and the others spin until it runs again. The loops call this instead: test before the exchange, pause between tries
// and, every ~16 us still held, hand the CPU to whatever is ready on it.
void PS4_SYSV_ABI LockJobQueue() {
    const std::atomic_ref lock(*Guest<u64*>(0x14ba6e0));
    for (u64 start = __rdtsc();;) {
        if (u64 free = 0; !lock.load(std::memory_order_relaxed) && lock.compare_exchange_strong(free, 1)) return;
        _mm_pause();
        if (__rdtsc() - start > 0x10000) {
#ifdef _WIN32
            SwitchToThread();
#else
            std::this_thread::yield();
#endif
            start = __rdtsc();
        }
    }
}

// 011A5E30 waits for a job group's count to reach zero in a bare loop, on a core of its own on the console. Here the
// waiting thread would keep a processor from the workers it waits for: the same pacing as the lock.
void PS4_SYSV_ABI WaitJobs(const std::atomic<s32>* pending) {
    for (u64 start = __rdtsc(); pending->load(std::memory_order_relaxed);) {
        _mm_pause();
        if (__rdtsc() - start > 0x10000) {
#ifdef _WIN32
            SwitchToThread();
#else
            std::this_thread::yield();
#endif
            start = __rdtsc();
        }
    }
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

// 011EF9E0: the frame's step, the TSC since its last call (02A77F40) in nominal frames, at least one and four above four.
// The game thread runs up to two frames ahead of the screen (the spare arenas), so a late frame the queue absorbs is still
// shown one vblank after the last, while its whole time as a step jumped the motion ahead (2.4 to 4 frames on one vblank,
// FPS steady: issue 128). The step is one frame while the clock's lead over the steps fits in that queue, and takes only
// what exceeds it (the screen dropped a vblank too); short catch-up frames pay the lead back. Frames on time forgive a
// little of what is left (0.6 frames a second at any rate), which would otherwise sit at the queue's depth after a load and
// leave no room for the next. Replayed at 59.94 Hz FIFO: 25 and 32 such jumps down to 5 and 11 (the rest real drops); at
// 479.52 Hz just under the rate the forgiving costs at most 0.14% of the game's speed.
// The cap is the game's four 59.94 Hz frames (66.7 ms) at any rate: four frames of 479.52 Hz slowed the game below 120 FPS.
using FrameStepFn = void(PS4_SYSV_ABI*)();
FrameStepFn original_frame_step;
void PS4_SYSV_ABI StepFrame() {
    constexpr float kQueued = 2.f, kForgive = 0.6f;  // frames the queue hides; lead forgiven a second, in frames on time
    static const float tsc = float(Libraries::Kernel::sceKernelGetTscFrequency());
    static float lead;  // the clock's frames the steps have not covered (negative: the steps ran ahead)
    original_frame_step();
    // The variable step only: not the fixed step (02A77F50) or the averaged and doubled ones (02A77F34).
    if ((*Guest<const u32*>(0x3cdcc0) & 3) != 1 || *Guest<const s32*>(0x1a77f50) || *Guest<const s32*>(0x1a77f34)) {
        lead = 0;
        return UpdateMotionSound();
    }
    const float rate = *Guest<const float*>(0x3cdc80), cap = 4.f * rate / GameFrameRate(60);
    const float elapsed = std::min(float(*Guest<const s64*>(0x1a77f40)) * rate / tsc, cap);
    lead = std::max(lead + elapsed - 1.f, -cap);
    const float step = 1.f + std::max(lead - kQueued, 0.f);
    lead -= step - 1.f;
    if (const float forgive = kForgive / rate; elapsed <= 1.f) lead -= std::clamp(lead, -forgive, forgive);
    float& dt = *Guest<float*>(0x3cdca0);
    const float k = step / (dt * rate);  // the channels (013CDCB0) scale with the step
    dt *= k;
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
    detours.insert(detours.end(), {
        {0x1ef9e0, reinterpret_cast<const void*>(StepFrame)},
        {0x1ea670, reinterpret_cast<const void*>(RunFrame)},
        {0x1f0f00, reinterpret_cast<const void*>(FlipArenas)},
        {0x1efe10, reinterpret_cast<const void*>(SetFrameRate)},
        {0x1a5e30, reinterpret_cast<const void*>(WaitJobs)},
    });
    if (config.nvidia_reflex) {
        constexpr u8 input[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x50};
        original_input_update = reinterpret_cast<InputUpdate>(PrepareTrampoline(0x1eec40, input));
        detours.emplace_back(0x1eec40, reinterpret_cast<const void*>(UpdateInput));
    }
}

void AddFramePatches(Core::Module& eboot, std::vector<MemoryPatch>& patches, const Config& config) {
    if (config.fps > 60) AddMotionSoundPatches(eboot, patches);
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
