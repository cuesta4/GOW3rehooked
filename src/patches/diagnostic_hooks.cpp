// SPDX-License-Identifier: GPL-2.0-or-later
#include "patches/hooks_internal.h"
#include "debug/dump_archive.h"
#include "debug/live_boom.h"
#include "main/host.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <format>
#include <immintrin.h>
#include <thread>

namespace Gow3 {
namespace {
using namespace Hooks;

[[gnu::always_inline]] inline u64 ArenaAllocImpl(u64 desc, u32 size, u32 align, void* ret_addr) {
    const u64 mask = align >= 4 ? align - 1u : 3u;
    const u64 n = (u64(size) + 3u) & ~3ull;
    auto* head = reinterpret_cast<std::atomic<u64>*>(desc);
    u64 cur = head->load(std::memory_order_relaxed), aligned = 0;
    for (;;) {
        aligned = (cur + mask) & ~mask;
        if (head->compare_exchange_weak(cur, aligned + n, std::memory_order_acq_rel, std::memory_order_relaxed)) break;
    }
    const u64 addr = u32(aligned) + *reinterpret_cast<const u64*>(desc + 8);
    if (LiveBoom::Wanted(LiveBoom::kTrackAllocs))
        LiveBoom::RecordAlloc(addr, u32(n), Caller(ret_addr), desc);
    return addr;
}

u64 PS4_SYSV_ABI ArenaAlloc(u64 desc, u64 /*unused*/, u32 size, u32 align) {
    return ArenaAllocImpl(desc, size, align, __builtin_return_address(0));
}

u64 PS4_SYSV_ABI ArenaAllocUntagged(u64 desc, u32 size, u32 align) {
    return ArenaAllocImpl(desc, size, align, __builtin_return_address(0));
}

// TEMP shadow trace (GOW3_SHADOW=1): texture lifetime and level loading without touching the frame. Hooks append
// 64-byte records to a lock-free ring; a separate thread drains it to _rehooked_/shadow-<time>.bin every 5 ms
// and adds a tick every 100 ms (engine frame counter, section loading flag and depth).
namespace Shadow {
enum Kind : u32 { View = 1, Rebase, Release, GpuMove, SectionOpen, WadOpen, Tick };
struct Record {
    u64 time_ns;
    u32 kind, x;
    u64 a, b;
    u32 data[8];  // View: final T#; SectionOpen/WadOpen: name (truncated, NUL-padded)
};
static_assert(sizeof(Record) == 64);
constexpr u64 kSlots = 1 << 16;
struct Slot { std::atomic<u64> seq; Record r; };
Slot* ring;
std::atomic<u64> head, lost;
const auto start = std::chrono::steady_clock::now();
using ViewFn = u64(PS4_SYSV_ABI*)(uintptr_t, uintptr_t);
using RebaseFn = u64(PS4_SYSV_ABI*)(uintptr_t, u32);
using ReleaseFn = u64(PS4_SYSV_ABI*)(uintptr_t*);
using MoveFn = u64(PS4_SYSV_ABI*)(u64, u64, u32);
using SectionFn = u64(PS4_SYSV_ABI*)(u32, u32, const char*);
ViewFn original_view;
RebaseFn original_rebase;
ReleaseFn original_release;
MoveFn original_move;
SectionFn original_section;

void Push(Kind kind, u32 x, u64 a, u64 b, const void* data = nullptr, size_t bytes = 0) {
    const u64 i = head.fetch_add(1, std::memory_order_relaxed);
    Slot& s = ring[i & (kSlots - 1)];
    s.r = {u64((std::chrono::steady_clock::now() - start).count()), kind, x, a, b, {}};
    if (data) std::memcpy(s.r.data, data, std::min(bytes, sizeof(s.r.data)));
    s.seq.store(i + 1, std::memory_order_release);
}
void PushName(Kind kind, u32 x, u64 a, u64 b, const char* name) {
    char text[32]{};
    const size_t n = name ? strnlen(name, 256) : 0;
    if (n) std::memcpy(text, name + (n > 31 ? n - 31 : 0), std::min<size_t>(n, 31));  // keep the tail: the file name
    Push(kind, x, a, b, text, sizeof(text));
}

// 011C7D70(node, texture): builds the final T# at node+0x20 (and its sampler after it).
u64 PS4_SYSV_ABI BuildView(uintptr_t node, uintptr_t texture) {
    const u64 result = original_view(node, texture);
    Push(View, 0, node, texture, reinterpret_cast<const void*>(node + 0x20), 32);
    return result;
}
// 011C8280(block, delta): compaction moves every view of the block; base at block+0x20.
u64 PS4_SYSV_ABI RebaseBlock(uintptr_t block, u32 delta) {
    Push(Rebase, delta, block, *reinterpret_cast<const u64*>(block + 0x20));
    return original_rebase(block, delta);
}
// 011C8D80(&texture.block): drops one reference, frees the backing at zero.
u64 PS4_SYSV_ABI ReleaseBlock(uintptr_t* field) {
    const uintptr_t block = *field;
    Push(Release, block ? *reinterpret_cast<const u32*>(block + 0x2c) : 0, block, block ? *reinterpret_cast<const u64*>(block + 0x20) : 0);
    return original_release(field);
}
// 011F1540(dst, src, bytes): overlap-safe GPU memmove of the texture heap compaction.
u64 PS4_SYSV_ABI GpuMemmove(u64 dst, u64 src, u32 bytes) {
    Push(GpuMove, bytes, dst, src);
    return original_move(dst, src, bytes);
}
// 011F5B90(a, b, name): opens a level memory section (asset type 20).
u64 PS4_SYSV_ABI OpenSection(u32 a, u32 b, const char* name) {
    const u64 section = original_section(a, b, name);
    PushName(SectionOpen, a, b, section, name);
    return section;
}

std::filesystem::path file_path;

void Drain(const std::stop_token& token) {
#ifdef _WIN32
    FILE* f = _wfopen(file_path.c_str(), L"wb");
#else
    FILE* f = std::fopen(file_path.c_str(), "wb");
#endif
    if (!f) return;
    std::fwrite("GOW3SHD1", 1, 8, f);
    u64 tail = 0, next_tick = 0;
    for (;;) {
        const bool stop = token.stop_requested();
        const u64 now = u64((std::chrono::steady_clock::now() - start).count());
        if (now >= next_tick) {
            Push(Tick, *Guest<const u32*>(0x1a7d754), *Guest<const u32*>(0x1a780a4), *Guest<const s8*>(0x3cdd60));
            next_tick = now + 100'000'000;
        }
        for (;;) {
            Slot& s = ring[tail & (kSlots - 1)];
            const u64 seq = s.seq.load(std::memory_order_acquire);
            if (seq == tail + 1) { std::fwrite(&s.r, sizeof(Record), 1, f); ++tail; continue; }
            if (seq > tail + 1) { lost += seq - 1 - tail; tail = seq - 1; continue; }  // lapped: skip to the oldest kept
            break;
        }
        std::fflush(f);
        if (stop) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    std::fclose(f);
}
std::jthread drain_thread;
} // namespace Shadow

// TEMP draw shadow (GOW3_DRAWLOG=1), plan phase 1: per draw/dispatch, what the draw reader would read (ctx fields,
// program objects, stage meta) plus each ctx's user data and a few context registers applied from the PM4 that ctx
// wrote since its chain head. `framecap drawcheck` compares it with the GPU-order replay of a simultaneous recording.
namespace DrawShadow {
enum Kind : u32 { DrawIndex = 1, DrawAuto, Dispatch, Submit, Lost };
struct Record {
    u64 pkt, ctx;              // Submit: head before, head after
    u32 kind, tid, dirty, resync;  // resync: 1 stream lost (restarted at the current segment), 2 packet not found
    u64 isa[2];                // PS, VS from the ctx program objects
    u64 pgm[2];                // PS, VS (CS: VS slot) PGM_LO/HI from the ctx's own PM4
    u32 user[2][16];           // PS, VS (CS: VS slot) user data from the ctx's own PM4
    u32 set[2], used[2];       // user data written by the ctx / referenced by the stage meta
    u32 field[8];              // ctx +0x48 blend, +0x4C raster, +0x54 depth, +0x58/+0x5C stencil ref, +0x60, +0x68, +0x6C
    u32 reg[12], reg_set;      // kRegs from the ctx's own SET_CONTEXT_REG
    u32 pad[7];
};
static_assert(sizeof(Record) == 320);
constexpr u32 kRegs[12]{0x08e, 0x08f, 0x200, 0x202, 0x203, 0x205, 0x1e0, 0x10b, 0x10c, 0x10d, 0x318, 0x012};
constexpr u64 kSlots = 1 << 15, kMainCtx = 0x1a78b58;
struct Slot { std::atomic<u64> seq; Record r; };
Slot* ring;
std::atomic<u64> head, lost;
using DrawIndexFn = void(PS4_SYSV_ABI*)(uintptr_t, u32, u64);
using DrawAutoFn = void(PS4_SYSV_ABI*)(uintptr_t, u32);
using DispatchFn = void(PS4_SYSV_ABI*)(uintptr_t, u32, u32, u32);
using SubmitFn = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64);
DrawIndexFn original_draw_index;
DrawAutoFn original_draw_auto;
DispatchFn original_dispatch;
SubmitFn original_submit;

void Push(const Record& r) {
    const u64 i = head.fetch_add(1, std::memory_order_relaxed);
    Slot& s = ring[i & (kSlots - 1)];
    s.r = r;
    s.seq.store(i + 1, std::memory_order_release);
}

// One ctx's own packet stream: segments are closed by 012122D0 as [u32 dwords to the link][packets][u64 next].
struct Stream {
    uintptr_t ctx;
    u64 head;
    const u32 *seg, *cursor;
    u32 sh[0x260], reg[12], reg_set;
    u64 sh_set[0x260 / 64];
};
thread_local Stream streams[4];
thread_local u32 victim;

bool InRing(const u32* p) {
    const u64 base = *Guest<const u64*>(kMainCtx + 0x528), size = *Guest<const u64*>(kMainCtx + 0x530);
    return u64(p) >= base && u64(p) < base + size;
}
void Apply(Stream& s, const u32* p, const u32* end) {
    while (p < end) {
        const u32 h = *p;
        if (h >> 30 != 3) { ++p; continue; }
        const u32 n = (h >> 16 & 0x3fff) + 1, op = h >> 8 & 0xff;
        if (p + 1 + n > end) break;
        const u32* b = p + 1;
        for (u32 k = 1; k < n; ++k) {
            const u32 r = (b[0] & 0xffff) + k - 1;
            if (op == 0x76 && r < 0x260) s.sh[r] = b[k], s.sh_set[r >> 6] |= 1ull << (r & 63);
            if (op == 0x69)
                for (u32 i = 0; i < 12; ++i)
                    if (kRegs[i] == r) s.reg[i] = b[k], s.reg_set |= 1u << i;
        }
        p += n + 1;
    }
}
Stream& Find(uintptr_t ctx) {
    const u64 chain = *reinterpret_cast<const u64*>(ctx + 0x40);
    Stream* s = nullptr;
    for (auto& t : streams)
        if (t.ctx == ctx) s = &t;
    if (!s) s = &streams[victim++ & 3];
    if (s->ctx != ctx || s->head != chain) {
        std::memset(s, 0, sizeof(*s));
        s->ctx = ctx, s->head = chain;
        s->seg = reinterpret_cast<const u32*>(chain), s->cursor = s->seg + 1;
    }
    return *s;
}
// Applies the ctx's packets from the cursor to `to`, following the closed segments in between.
u32 Advance(Stream& s, uintptr_t ctx, const u32* to) {
    const auto* seg = *reinterpret_cast<const u32* const*>(ctx);
    for (u32 guard = 0; s.seg != seg; ++guard) {
        if (guard == 4096 || !InRing(s.seg) || !*s.seg) return s.seg = seg, s.cursor = to, 1;
        const u32* end = s.seg + *s.seg;
        Apply(s, s.cursor, end);
        u64 next;
        std::memcpy(&next, end, 8);
        s.seg = reinterpret_cast<const u32*>(next), s.cursor = s.seg + 1;
    }
    Apply(s, s.cursor, to);
    return 0;
}
// User data registers the stage meta references: table pointer pairs, direct data, inline T#/S#/V# selectors.
u32 Used(const u8* stage) {
    u32 m = 0;
    for (u32 o : {0x0f, 0x10, 0x11, 0x12, 0x13, 0x15, 0x16, 0x17})
        if (stage[o] < 16) m |= 3u << stage[o];
    if (stage[0x1b] < 16) m |= ((1u << std::min<u32>(stage[0x1c], 16)) - 1) << stage[0x1b];
    for (auto [o, n] : {std::pair{0x2a, 8}, {0x6a, 8}, {0xaa, 4}, {0xea, 4}, {0x12a, 4}})
        for (u32 i = 0; i < 32; ++i) {
            const u16 sel = *reinterpret_cast<const u16*>(stage + o + 2 * i);
            if (sel != 0xffff && sel & 0x8000) m |= ((1u << n) - 1) << (sel & 0xf);
        }
    return m & 0xffff;
}
u64 Isa(uintptr_t program) {
    return program ? (u64(*reinterpret_cast<const u32*>(program + 8)) | u64(*reinterpret_cast<const u32*>(program + 0xc)) << 32) << 8 : 0;
}
// After the packet was written: `back` dwords before the cursor (packet + trailing NOP/event).
void Log(uintptr_t ctx, Kind kind, u32 back, u32 op) {
    const auto* cmd = *reinterpret_cast<const u32* const*>(ctx + 0x10);
    const u32* pkt = cmd - back;
    Record r{};
    if ((*pkt >> 8 & 0xff) != op) pkt = cmd, r.resync = 2;
    Stream& s = Find(ctx);
    r.resync |= Advance(s, ctx, pkt);
    s.cursor = cmd;
    r.pkt = u64(pkt), r.ctx = ctx, r.kind = kind, r.tid = Gow3::ThreadId(), r.dirty = *reinterpret_cast<const u32*>(ctx + 0x64);
    const bool compute = kind == Dispatch;
    for (u32 i = 0; i < 2; ++i) {
        const u32 user = compute ? 0x240 : i ? 0x4c : 0x0c, pgm = compute ? 0x20c : i ? 0x48 : 0x08;
        if (compute && !i) continue;
        std::memcpy(r.user[i], s.sh + user, 64);
        for (u32 k = 0; k < 16; ++k) r.set[i] |= u32(s.sh_set[(user + k) >> 6] >> ((user + k) & 63) & 1) << k;
        r.pgm[i] = (u64(s.sh[pgm]) | u64(s.sh[pgm + 1]) << 32) << 8;
        const auto* stage = reinterpret_cast<const u8*>(ctx + (i ? 0x260 : 0x98));
        if (!compute) r.isa[i] = Isa(*reinterpret_cast<const uintptr_t*>(stage)), r.used[i] = Used(stage);
    }
    for (u32 i = 0; auto o : {0x48, 0x4c, 0x54, 0x58, 0x5c, 0x60, 0x68, 0x6c}) r.field[i++] = *reinterpret_cast<const u32*>(ctx + o);
    std::memcpy(r.reg, s.reg, sizeof(r.reg)), r.reg_set = s.reg_set;
    Push(r);
}
// 0123A230(ctx, count, index address): DRAW_INDEX_2 + NOP/event (8 dwords).
void PS4_SYSV_ABI DrawIndex2(uintptr_t ctx, u32 count, u64 indices) {
    original_draw_index(ctx, count, indices);
    Log(ctx, DrawIndex, 8, 0x27);
}
// 0123A170(ctx, count): DRAW_INDEX_AUTO + NOP/event (5 dwords).
void PS4_SYSV_ABI DrawIndexAuto(uintptr_t ctx, u32 count) {
    original_draw_auto(ctx, count);
    Log(ctx, DrawAuto, 5, 0x2d);
}
// 0123A380(ctx, x, y, z): DISPATCH_DIRECT + NOP/event (7 dwords).
void PS4_SYSV_ABI DispatchDirect(uintptr_t ctx, u32 x, u32 y, u32 z) {
    original_dispatch(ctx, x, y, z);
    Log(ctx, Dispatch, 7, 0x15);
}
// 011A2AA0: frame submit; the main ctx chain head before/after keys the recording's frames.
u64 PS4_SYSV_ABI SubmitFrame(u64 a, u64 b, u64 c, u64 d, u64 e, u64 f) {
    const u64 before = *Guest<const u64*>(kMainCtx + 0x40);
    const u64 result = original_submit(a, b, c, d, e, f);
    Record r{};
    r.kind = Submit, r.pkt = before, r.ctx = *Guest<const u64*>(kMainCtx + 0x40), r.tid = Gow3::ThreadId();
    Push(r);
    return result;
}

std::filesystem::path file_path;

void Drain(const std::stop_token& token) {
#ifdef _WIN32
    FILE* f = _wfopen(file_path.c_str(), L"wb");
#else
    FILE* f = std::fopen(file_path.c_str(), "wb");
#endif
    if (!f) return;
    std::fwrite("GOW3DRW1", 1, 8, f);
    u64 tail = 0;
    for (;;) {
        const bool stop = token.stop_requested();
        for (;;) {
            Slot& s = ring[tail & (kSlots - 1)];
            const u64 seq = s.seq.load(std::memory_order_acquire);
            if (seq == tail + 1) { std::fwrite(&s.r, sizeof(Record), 1, f); ++tail; continue; }
            if (seq > tail + 1) { lost += seq - 1 - tail; tail = seq - 1; continue; }
            break;
        }
        std::fflush(f);
        if (stop) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    Record r{};
    r.kind = Lost, r.pkt = lost;
    std::fwrite(&r, sizeof(r), 1, f);
    std::fclose(f);
}
std::jthread drain_thread;
} // namespace DrawShadow

// Light log (GOW3_LIGHTLOG=1): the light lists the engine builds, for lighting bugs (an object too dark, too
// bright or flickering). Each distinct list is logged once, up to kLines per hook.
// 011A6080(item, set, filtered) copies an object's light set (offsets of pos/color/dir/flags at set[0..3], light
//    counts of the three types at set[4..6], capacity set[7]) into the VS's interleaved 48-byte records, dropping lights
//    whose flag byte has bit 7 when filtered; the item receives the counts at +0x1c8/+0x1cc/+0x1d0.
// 011C4860 builds the light set of one chunk of objects (Chunk).
// 012E2690 counts the lights that touch a dynamic chunk (Query); small results come with every nearby light's verdict.
namespace LightLog {
using CopyFn = void(PS4_SYSV_ABI*)(u64, u64, u64);
CopyFn original_copy;
std::atomic<u32> calls, copy_lines;
constexpr u32 kSeen = 1 << 16, kLines = 8192;  // signatures kept, lines per hook
std::atomic<u64> seen[kSeen]; // signatures already logged (open addressing, 0 = free)
// A signature not logged yet; a full neighbourhood counts as logged, so a hook costs a few probes even once the table fills.
bool Fresh(u64 key) {
    for (u32 n = 0, i = u32(key % kSeen); n < 16; ++n, i = (i + 1) % kSeen) {
        u64 entry = seen[i].load(std::memory_order_relaxed);
        if (!entry && seen[i].compare_exchange_strong(entry, key)) return true;
        if (entry == key) return false;
    }
    return false;
}
void PS4_SYSV_ABI Copy(u64 item, u64 set, u64 filtered) {
    original_copy(item, set, filtered);
    if (!set) return;
    const auto* h = reinterpret_cast<const u32*>(set);
    const auto* out = reinterpret_cast<const u32*>(item + 0x1c8);
    const auto* flags = reinterpret_cast<const signed char*>(set + h[3]);
    const u32 total = h[4] + h[5] + h[6];
    u32 flagged = 0;
    for (u32 i = 0; i < total && i < 64; ++i) flagged += flags[i] < 0;
    const u32 call = calls.fetch_add(1, std::memory_order_relaxed);
    u64 key = 0;
    for (const u32 v : {1u, h[4], h[5], h[6], h[7], u32(u8(filtered) != 0), flagged, out[0], out[1], out[2]}) key = key * 131 + v;
    if (!Fresh(key | 1ull << 63) || copy_lines.fetch_add(1, std::memory_order_relaxed) >= kLines) return;
    std::string text = std::format("Lights #{} set {:#x} raw {}/{}/{} cap {} filtered {} flagged {} out {}/{}/{}", call, set, h[4], h[5], h[6], h[7],
                                   u32(u8(filtered) != 0), flagged, out[0], out[1], out[2]);
    const auto* pos = reinterpret_cast<const float*>(set + h[0]);
    const auto* color = reinterpret_cast<const float*>(set + h[1]);
    for (u32 i = 0; i < total && i < 12; ++i)
        text += std::format("\nLights   light {} flag {:#04x} pos {:.1f} {:.1f} {:.1f} invr {:.4f} color {:.2f} {:.2f} {:.2f} i {:.2f}", i, u8(flags[i]), pos[i * 4],
                            pos[i * 4 + 1], pos[i * 4 + 2], pos[i * 4 + 3], color[i * 4], color[i * 4 + 1], color[i * 4 + 2], color[i * 4 + 3]);
    Log(text);
}
// 012E2690(xmm0 sphere, flags, mask, lights, count, max) counts the lights (0x50 bytes each: x y z radius at +0, flags at +0x30,
// group mask at +0x34) that touch a dynamic chunk's sphere and pass the type test (bit 24 of the light flags == bit 2 of
// `flags`), the 0x10/0x20/0xc bits and (light mask & mask). Small results are logged with the verdict of every nearby light.
using QueryFn = u32(PS4_SYSV_ABI*)(__m128, u32, u32, const u8*, u32, u32);
QueryFn original_query;
std::atomic<u32> query_lines;
u32 PS4_SYSV_ABI Query(__m128 sphere, u32 flags, u32 mask, const u8* lights, u32 count, u32 max) {
    const u32 result = original_query(sphere, flags, mask, lights, count, max);
    if (result > 8 || !lights) return result;
    alignas(16) float s[4];
    _mm_store_ps(s, sphere);
    u64 key = 0;
    for (const u32 v : {3u, u32(s[0] / 4), u32(s[1] / 4), u32(s[2] / 4), u32(s[3] / 2), flags, mask, result}) key = key * 131 + v;
    if (!Fresh(key | 1ull << 63) || query_lines.fetch_add(1, std::memory_order_relaxed) >= kLines) return result;
    std::string text = std::format("Lights query sphere {:.1f} {:.1f} {:.1f} r {:.1f} flags {:#x} mask {:#x} lights {} result {}", s[0], s[1], s[2], s[3], flags, mask, count, result);
    u32 shown = 0;
    for (u32 i = 0; i < count && shown < 14; ++i) {
        const auto* l = reinterpret_cast<const float*>(lights + u64(i) * 0x50);
        const float dx = l[0] - s[0], dy = l[1] - s[1], dz = l[2] - s[2], reach = l[3] + s[3];
        const float distance = std::sqrt(dx * dx + dy * dy + dz * dz);
        if (distance > reach + 40.f) continue;
        const u32 light_flags = *reinterpret_cast<const u32*>(lights + u64(i) * 0x50 + 0x30), light_mask = *reinterpret_cast<const u32*>(lights + u64(i) * 0x50 + 0x34);
        ++shown;
        text += std::format("\nLights   light {} pos {:.1f} {:.1f} {:.1f} r {:.1f} dist {:.1f} touch {} flags {:#x} mask {:#x} type_ok {} mask_ok {} col {:.3f} {:.3f} {:.3f} i {:.3f}", i, l[0], l[1], l[2], l[3], distance,
                            distance * distance < reach * reach, light_flags, light_mask, ((light_flags >> 24) & 1) == ((flags & 4) != 0), (light_mask & mask) != 0, l[8], l[9], l[10], l[11]);
    }
    Log(text);
    return result;
}
// 011C4860(ctx, a2, chunk, spheres, visible, out; stack: a7) builds the light set of one chunk of objects (chunk+0xa8 objects
// from index chunk+0xaa) in thread-local scratch and returns it: the lights that overlap the sphere (x, y, z, radius) of
// every object whose bit is set in `visible`; chunk+0x60 holds the chunk sphere computed from the visible objects.
using ChunkFn = u64(PS4_SYSV_ABI*)(u64, u64, u64, u64, u64, u64, u64);
ChunkFn original_chunk;
std::atomic<u32> chunk_lines;
u64 PS4_SYSV_ABI Chunk(u64 ctx, u64 a2, u64 chunk, u64 spheres, u64 visible, u64 out, u64 a7) {
    const u64 set = original_chunk(ctx, a2, chunk, spheres, visible, out, a7);
    const auto* h = reinterpret_cast<const u32*>(set);
    const u32 objects = *reinterpret_cast<const u16*>(chunk + 0xa8), first = *reinterpret_cast<const u16*>(chunk + 0xaa);
    const auto* sphere = reinterpret_cast<const float*>(spheres);
    const auto* chunk_sphere = reinterpret_cast<const float*>(chunk + 0x60);
    const auto shown = [&](u32 i) { return reinterpret_cast<const u8*>(visible)[(first + i) >> 3] >> ((first + i) & 7) & 1; };
    u32 visible_count = 0;
    for (u32 i = 0; i < objects; ++i) visible_count += shown(i);
    u64 key = 0;
    for (const u32 v : {2u, h[4], h[5], h[6], objects, visible_count, u32(sphere[0] / 8), u32(sphere[3] / 4)}) key = key * 131 + v;
    if (!Fresh(key | 1ull << 63) || chunk_lines.fetch_add(1, std::memory_order_relaxed) >= kLines) return set;
    std::string list;
    for (u32 i = 0, n = 0; i < objects && n < 6; ++i)
        if (shown(i)) ++n, list += std::format(" ({:.1f} {:.1f} {:.1f} r {:.1f})", sphere[i * 4], sphere[i * 4 + 1], sphere[i * 4 + 2], sphere[i * 4 + 3]);
    std::string text = std::format("Lights chunk {:#x} objects {} visible {} chunk sphere {:.1f} {:.1f} {:.1f} r {:.1f} lights {}/{}/{} spheres{}", chunk, objects,
                                   visible_count, chunk_sphere[0], chunk_sphere[1], chunk_sphere[2], chunk_sphere[3], h[4], h[5], h[6], list);
    const auto* pos = reinterpret_cast<const float*>(set + h[0]);
    const auto* color = reinterpret_cast<const float*>(set + h[1]);
    const u32 total = h[4] + h[5] + h[6];
    if (total <= 8)
        for (u32 i = 0; i < total; ++i)
            text += std::format("\nLights   chunk light {} pos {:.1f} {:.1f} {:.1f} invr {:.4f} color {:.2f} {:.2f} {:.2f}", i, pos[i * 4], pos[i * 4 + 1], pos[i * 4 + 2],
                                pos[i * 4 + 3], color[i * 4], color[i * 4 + 1], color[i * 4 + 2]);
    Log(text);
    return set;
}
} // namespace LightLog
} // namespace

void ShadowFileOpen(const char* path) {
    if (!Shadow::ring || !path) return;
    const size_t n = strnlen(path, 256);
    if (n > 4 && !CompareCaseInsensitive(path + n - 4, ".wad")) Shadow::PushName(Shadow::WadOpen, 0, 0, 0, path);
}

void StopDiagnosticHooks() {
    auto stop_and_adopt = [](std::jthread& thread, std::filesystem::path& path) {
        if (!thread.joinable()) return;
        thread.request_stop();
        thread.join();
        if (!path.empty()) {
            DumpArchive::AdoptFile(path.filename().string(), path);
            path.clear();
        }
    };
    stop_and_adopt(Shadow::drain_thread, Shadow::file_path);
    stop_and_adopt(DrawShadow::drain_thread, DrawShadow::file_path);
}

namespace Hooks {
void AddDiagnosticHooks(Detours& detours) {
    if (DebugEnabled()) {
        detours.emplace_back(0x1aabe0, reinterpret_cast<const void*>(ArenaAlloc));          // boom: who allocated a block
        detours.emplace_back(0x1aab20, reinterpret_cast<const void*>(ArenaAllocUntagged));  // boom: untagged arena allocs (bones, skinning)
    }
    if (DebugDeep("GOW3_SHADOW")) {
        constexpr u8 view[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x50, 0x48, 0x89, 0xf3};
        constexpr u8 rebase[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x53, 0x49, 0x89, 0xfe};
        constexpr u8 release[]{0x55, 0x48, 0x89, 0xe5, 0x53, 0x50, 0x48, 0x89, 0xfb, 0x48, 0x8b, 0x03, 0xff, 0x48, 0x2c};
        constexpr u8 frame[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x18};
        Shadow::original_view = reinterpret_cast<Shadow::ViewFn>(PrepareTrampoline(0x1c7d70, view));
        Shadow::original_rebase = reinterpret_cast<Shadow::RebaseFn>(PrepareTrampoline(0x1c8280, rebase));
        Shadow::original_release = reinterpret_cast<Shadow::ReleaseFn>(PrepareTrampoline(0x1c8d80, release));
        Shadow::original_move = reinterpret_cast<Shadow::MoveFn>(PrepareTrampoline(0x1f1540, frame));
        Shadow::original_section = reinterpret_cast<Shadow::SectionFn>(PrepareTrampoline(0x1f5b90, frame));
        detours.insert(detours.end(), {{0x1c7d70, reinterpret_cast<const void*>(Shadow::BuildView)},
                                       {0x1c8280, reinterpret_cast<const void*>(Shadow::RebaseBlock)},
                                       {0x1c8d80, reinterpret_cast<const void*>(Shadow::ReleaseBlock)},
                                       {0x1f1540, reinterpret_cast<const void*>(Shadow::GpuMemmove)},
                                       {0x1f5b90, reinterpret_cast<const void*>(Shadow::OpenSection)}});
        Shadow::ring = new Shadow::Slot[Shadow::kSlots]();
        Shadow::file_path = PortDirectory() / std::format("shadow-{:%Y%m%d-%H%M%S}.bin",
                                                          std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
        Shadow::drain_thread = std::jthread(Shadow::Drain);
    }
    if (DebugDeep("GOW3_DRAWLOG")) {
        constexpr u8 draw_index[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x50, 0x49, 0x89, 0xd7, 0x41, 0x89, 0xf6};
        constexpr u8 draw_auto[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x41, 0x89, 0xf6, 0x48, 0x89, 0xfb, 0x48, 0x8b, 0x4b, 0x08};
        constexpr u8 dispatch[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x54, 0x53, 0x41, 0x89, 0xce};
        constexpr u8 submit[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x53, 0x48, 0x81, 0xec, 0x08, 0xc0, 0x00, 0x00};
        DrawShadow::original_draw_index = reinterpret_cast<DrawShadow::DrawIndexFn>(PrepareTrampoline(0x23a230, draw_index));
        DrawShadow::original_draw_auto = reinterpret_cast<DrawShadow::DrawAutoFn>(PrepareTrampoline(0x23a170, draw_auto));
        DrawShadow::original_dispatch = reinterpret_cast<DrawShadow::DispatchFn>(PrepareTrampoline(0x23a380, dispatch));
        DrawShadow::original_submit = reinterpret_cast<DrawShadow::SubmitFn>(PrepareTrampoline(0x1a2aa0, submit));
        detours.insert(detours.end(), {{0x23a230, reinterpret_cast<const void*>(DrawShadow::DrawIndex2)},
                                       {0x23a170, reinterpret_cast<const void*>(DrawShadow::DrawIndexAuto)},
                                       {0x23a380, reinterpret_cast<const void*>(DrawShadow::DispatchDirect)},
                                       {0x1a2aa0, reinterpret_cast<const void*>(DrawShadow::SubmitFrame)}});
        DrawShadow::ring = new DrawShadow::Slot[DrawShadow::kSlots]();
        DrawShadow::file_path = PortDirectory() / std::format("draws-{:%Y%m%d-%H%M%S}.bin",
                                                              std::chrono::floor<std::chrono::seconds>(std::chrono::system_clock::now()));
        DrawShadow::drain_thread = std::jthread(DrawShadow::Drain);
    }
    if (DebugDeep("GOW3_LIGHTLOG")) { // the per-object copy, the per-chunk build and the light query, together
        constexpr u8 light_query[]{0x55, 0x41, 0x56, 0x53, 0x31, 0xc0, 0x85, 0xc9, 0x0f, 0x84, 0x07, 0x02, 0x00, 0x00};
        constexpr u8 light_chunk[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x68};
        constexpr u8 light_copy[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x28};
        LightLog::original_query = reinterpret_cast<LightLog::QueryFn>(PrepareTrampoline(0x2e2690, light_query, 8));
        LightLog::original_chunk = reinterpret_cast<LightLog::ChunkFn>(PrepareTrampoline(0x1c4860, light_chunk));
        LightLog::original_copy = reinterpret_cast<LightLog::CopyFn>(PrepareTrampoline(0x1a6080, light_copy));
        detours.insert(detours.end(), {{0x2e2690, reinterpret_cast<const void*>(LightLog::Query)},
                                       {0x1c4860, reinterpret_cast<const void*>(LightLog::Chunk)},
                                       {0x1a6080, reinterpret_cast<const void*>(LightLog::Copy)}});
    }
}
} // namespace Hooks
} // namespace Gow3
