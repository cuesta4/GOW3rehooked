// SPDX-FileCopyrightText: Copyright 2024-2026 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
#include "patches/memory_patcher.h"
#include "debug/debug.h"
#include "main/host.h"
#include "orbis/core/loader/elf.h"
#include "orbis/core/memory.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <deque>
#include <format>
#include <mutex>
#include <stdexcept>
#include <utility>

namespace Gow3 {
namespace {
// Every applied patch, for tools/gowscope: it lists them and writes `expected` or `replacement` back to turn one off or on.
struct PatchRecord {
    u64 rva;
    u64 size;
    const u8* expected;
    const u8* replacement;
    const char* source;
};
std::mutex patch_table_mutex;
std::deque<MemoryPatch> applied_patches;  // stable addresses for the records' byte pointers
std::vector<PatchRecord> patch_records;

void AddUltrawideProjection(Core::Module& eboot, std::vector<MemoryPatch>& patches, float scale) {
    constexpr u64 rva = 0x1cc20f;
    u8 code[]{0xc5, 0xfa, 0x5e, 0x85, 0x2c, 0xff, 0xff, 0xff, // vdivss xmm0, xmm0, [rbp-0xd4]
              0xc5, 0xfa, 0x59, 0x05, 5, 0, 0, 0,              // vmulss xmm0, xmm0, [rip+5]
              0xe9, 0, 0, 0, 0,                                // jmp site + 8
              0, 0, 0, 0};                                     // aspect scale
    const auto site = eboot.GetBaseAddress() + rva;
    void* page{};
    constexpr u64 page_size = 0x4000;
    if (eboot.memory->MapMemory(&page, eboot.GetBaseAddress(), page_size, Core::MemoryProt::CpuReadWrite,
                                Core::MemoryMapFlags::NoFlags, Core::VMAType::System, "gow3 ultrawide projection"))
        throw std::runtime_error("Map ultrawide projection");
    const auto stub = reinterpret_cast<uintptr_t>(page);
    const s64 to_stub = s64(stub) - s64(site + 5), to_site = s64(site + 8) - s64(stub + 21);
    if (!std::in_range<s32>(to_stub) || !std::in_range<s32>(to_site))
        throw std::runtime_error("Ultrawide projection stub out of rel32 range");

    const s32 back = s32(to_site), forward = s32(to_stub);
    std::memcpy(code + 17, &back, sizeof(back));
    std::memcpy(code + 21, &scale, sizeof(scale));
    std::memcpy(page, code, sizeof(code));
    if (eboot.memory->Protect(stub, page_size, Core::MemoryProt::CpuRead | Core::MemoryProt::CpuExec))
        throw std::runtime_error("Protect ultrawide projection");

    std::vector<u8> jump{0xe9, 0, 0, 0, 0, 0x0f, 0x1f, 0x00};
    std::memcpy(jump.data() + 1, &forward, sizeof(forward));
    patches.push_back({rva, {code, code + 8}, std::move(jump)});
}
} // namespace
} // namespace Gow3

#ifdef _WIN32
#define GOW3_EXPORT extern "C" __declspec(dllexport)
#else
#define GOW3_EXPORT extern "C" __attribute__((visibility("default")))
#endif
// Applied patches (rva relative to the EBOOT base); the array is valid until the next batch is applied.
GOW3_EXPORT const Gow3::PatchRecord* gow3_patches(u64* count) {
    std::scoped_lock lock(Gow3::patch_table_mutex);
    *count = Gow3::patch_records.size();
    return Gow3::patch_records.data();
}

namespace Gow3 {
void MemoryPatcher::Apply(std::span<const MemoryPatch> patches, const char* source) {
    for (size_t i = 0; i < patches.size(); ++i) {
        const auto& p = patches[i];
        if (p.expected.empty() || p.expected.size() != p.replacement.size() ||
            !module.Contains(p.rva, p.expected.size()))
            throw std::runtime_error("Invalid patch range");
        if (std::memcmp(reinterpret_cast<const void*>(module.GetBaseAddress() + p.rva),
                        p.expected.data(), p.expected.size()))
            throw std::runtime_error("Patch original bytes do not match");
        for (size_t j = 0; j < i; ++j) {
            const auto& other = patches[j];
            if (p.rva < other.rva + other.expected.size() && other.rva < p.rva + p.expected.size())
                throw std::runtime_error("Overlapping patches");
        }
    }
    // Startup-only: write the loader's backing allocation without changing guest permissions.
    try {
        for (const auto& p : patches)
            if (!module.memory->TryWriteBacking(reinterpret_cast<void*>(module.GetBaseAddress() + p.rva),
                                                 p.replacement.data(), p.replacement.size()))
                throw std::runtime_error("Patch range has no writable loader backing");
#ifdef _WIN32
        if (!FlushInstructionCache(GetCurrentProcess(), nullptr, 0))
            throw std::runtime_error(HostError("Publish memory patches"));
#endif
    } catch (...) {
        for (const auto& p : patches)
            module.memory->TryWriteBacking(reinterpret_cast<void*>(module.GetBaseAddress() + p.rva),
                                            p.expected.data(), p.expected.size());
#ifdef _WIN32
        FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
#endif
        throw;
    }
    if (!Gow3::DebugEnabled()) return;  // the table serves tools/gowscope in debug runs
    std::scoped_lock lock(patch_table_mutex);
    for (const auto& p : patches) {
        const auto& kept = applied_patches.emplace_back(p);
        patch_records.push_back({kept.rva, kept.expected.size(), kept.expected.data(), kept.replacement.data(), source});
    }
}

bool IsSupportedEboot(const std::filesystem::path& path) {
    struct Site {
        u64 rva;
        std::array<u8, 5> bytes;
        u32 size;
    };
    // Three of ApplyGamePatches' originals: the heap size, the save count and the save table size.
    static constexpr Site sites[]{{0x000db, {0x00, 0x00, 0x00, 0xb0}, 4}, {0x210a76, {0x83, 0x7f, 0x20, 0x1f}, 4},
                                  {0x21e3cd, {0xbf, 0x40, 0x04, 0x00, 0x00}, 5}};
    Core::Loader::Elf elf;
    elf.Open(path);
    if (!elf.IsElfFile()) return false;
    const auto headers = elf.GetProgramHeader();
    return std::ranges::all_of(sites, [&](const Site& s) {
        const auto h = std::ranges::find_if(headers, [&](const auto& h) {
            return h.p_type == PT_LOAD && s.rva >= h.p_vaddr && s.rva + s.size <= h.p_vaddr + h.p_filesz;
        });
        std::array<u8, 5> got{};
        if (h == headers.end()) return false;
        elf.LoadSegment(reinterpret_cast<u64>(got.data()), h->p_offset + (s.rva - h->p_vaddr), s.size);
        return std::memcmp(got.data(), s.bytes.data(), s.size) == 0;
    });
}

void ApplyGamePatches(Core::Module& eboot, const Config& config) {
    std::vector<MemoryPatch> patches;
    const auto value = [&](u64 rva, u32 original, u32 replacement, u32 size = 4) {
        const auto bytes = [size](u32 v) { return std::vector<u8>(reinterpret_cast<const u8*>(&v), reinterpret_cast<const u8*>(&v) + size); };
        patches.push_back({rva, bytes(original), bytes(replacement)});
    };
    // 64 manual saves plus AUTOSAVE/USERDATA; each directory name remains 32 bytes.
    patches.push_back({0x210a76, {0x83, 0x7f, 0x20, 0x1f}, {0x83, 0x7f, 0x20, 0x3f}});
    for (const u64 rva : {0x21e3cd, 0x21e42f})
        patches.push_back({rva, {0xbf, 0x40, 0x04, 0x00, 0x00}, {0xbf, 0x40, 0x08, 0x00, 0x00}});
    for (const u64 rva : {0x21e3e8, 0x21e446})
        patches.push_back({rva, {0xb9, 0x22, 0x00, 0x00, 0x00}, {0xb9, 0x42, 0x00, 0x00, 0x00}});
    // User Malloc (General Heap) reduction from 2816 MiB (0xB0000000) to 1888 MiB (0x76000000).
    // Verified in Ghidra at FUN_010000a0 and FUN_010002f0 (allocate, map, mspace create).
    for (const u64 rva : {0x000db, 0x00115, 0x0013c, 0x0031a, 0x0034f, 0x0037a}) {
        value(rva, 0xb0000000, 0x76000000);
    }
    // Resolution patches (kvicken + cuesta4): output size, the fixed 1920x1080 pool render target and its users, and
    // the half-resolution luminance buffers; all of them below 1080p too, since effects sample them with the scene's
    // texel size. Every option includes the Texture Corruption Fix: Video Arena 1.25 GiB -> `arena`.
    // The guest renders at RenderSize (the output resolution scaled down under DLSS), so it is patched to that size.
    const auto [render_width, render_height] = RenderSize(config);
    const auto& output = Resolutions[config.resolution];
    const Resolution resolution{output.name, int(render_width), int(render_height), output.aspect};
    if (render_width != 1920 || render_height != 1080) {
        struct Site { u64 rva; u32 size; bool height, half; };
        static constexpr Site sites[]{
            {0x1f0c5b, 4, false}, {0x1f0c63, 4, true}, {0x1f0c6c, 2, false}, {0x1f0c73, 2, true},
            {0x1643e3, 4, true}, {0x1643f0, 4, false}, {0x1ff889, 4, false}, {0x1ff88f, 4, true},
            {0x3c46b4, 4, false}, {0x3c46b8, 4, true}, {0x16bb72, 4, true}, {0x20965d, 4, true},
            {0x3f2a3c, 4, false, true}, {0x3f2a40, 4, true, true},
        };
        for (const auto& site : sites) {
            const u32 divisor = site.half ? 2 : 1;
            value(site.rva, (site.height ? 1080 : 1920) / divisor, u32(site.height ? resolution.height : resolution.width) / divisor, site.size);
        }
    }
    // The guest initializes both aspect ratios to 16:9 regardless of the buffer size. Use the output aspect so
    // even-rounded DLSS render sizes (e.g. 2560x1440 Balanced -> 1484x834, diff +12) do not trip non-16:9 patches.
    const int width_error = output.AspectDifference();
    if (width_error > 9 || width_error < -9) {
        const u32 aspect = std::bit_cast<u32>(float(output.width) / float(output.height));
        // Exactly 4:3 in the second field selects the original 16:9 letterbox mode.
        value(0x1f0c77, 0x3fe38e39, aspect);
        value(0x1f0c7b, 0x3fe38e39, aspect + (output.aspect == AspectRatio::Standard));
    }
    if (width_error > 9) {
        const float scale = float(output.width * 9) / (output.height * 16);
        // Photo mode initializes its HUD camera width in code.
        value(0x0c0339, 0x42000000, std::bit_cast<u32>(32.f * scale));
        AddUltrawideProjection(eboot, patches, scale);
    }
    // fxGodRays tests the sun's occlusion on an 11x11 depth grid this many pixels / 32 apart (FxGodRaysRender; 96: 1.6% of
    // a 1080p width). Above 1080p a thin occluder covered it whole and the rays flickered: 2% of a 16:9 width everywhere.
    value(0x356f70, 0x42c00000, std::bit_cast<u32>(0.02f / 0.3125f * 16.f / 9.f * float(resolution.height)));
    // Screen grabs (FUN_01196b50) size their copy as trunc(size * size * rcpps(size)): 1919.9999 at 1920 wide, 1023.9999 at
    // 1024 high. The uncopied last row went black under the Hera garden lens. Round to nearest instead.
    for (const u64 rva : {0x196caf, 0x196d22}) patches.push_back({rva + 2, {0x2c}, {0x2d}});
    value(0x3cd918, 0x50000000, VideoArenaHighByte(config) << 24);
    if (const unsigned msaa = EffectiveMsaa(config); msaa != 2) value(0x3cdcd0, 1, std::countr_zero(msaa));
    // SCR_RopeSkinned: count substeps at 59.94 Hz. Larger integration steps produce NaNs at 30 FPS (#198).
    if (config.fps < 60) value(0x13413c, 0x3cdc80 - 0x134140, 0x35dd04 - 0x134140);
    if (config.fps != 60) { // Keep swing normalization at the original 59.94 Hz for every other rate.
        patches.push_back({0x08ff0a, {0x48, 0x8d, 0x05, 0x6f, 0xdd, 0x33, 0x00}, {0x48, 0x8d, 0x05, 0xf3, 0xdd, 0x2c, 0x00}});
        // The timing helper alone reads these constants. Preserve its original maximum delta, 4/59.94 s.
        value(0x35dca8, 0x43c80000, std::bit_cast<u32>(400.f * (static_cast<float>(config.fps) / 60.f)));
        value(0x35dcac, 0x40800000, std::bit_cast<u32>(4.f * (static_cast<float>(config.fps) / 60.f)));
    }
    if (config.skip_intro) { // Skip Intro (cuesta4): skips the initial logos.
        patches.push_back({0x184940, {0x75, 0x34}, {0xeb, 0x34}});
        patches.push_back({0x0c8430, {0x48, 0x8d, 0x05, 0xa5, 0x5b, 0x38, 0x00, 0x8b, 0x00, 0xc3, 0x66, 0x0f, 0x1f, 0x44, 0x00, 0x00},
                                     {0xc7, 0x05, 0x1e, 0x0e, 0x9b, 0x01, 0x01, 0x00, 0x00, 0x00, 0xb8, 0x01, 0x00, 0x00, 0x00, 0xc3}});
        patches.push_back({0x01b36a, {0xe8, 0x11, 0x99, 0x09, 0x00}, {0xe8, 0x21, 0x6f, 0x1f, 0x00}});
        patches.push_back({0x212290, {0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90, 0x90},
                                     {0xc7, 0x05, 0xbe, 0x6f, 0x86, 0x01, 0x01, 0x00, 0x00, 0x00, 0xe9, 0xe1, 0x29, 0xea, 0xff}});
    }
    if (config.skip_videos) { // Skip Any Video With X Button (cuesta4).
        patches.push_back({0x01b2a3, {0x75, 0x4a}, {0x75, 0x42}});
        patches.push_back({0x01b2e7, {0x85, 0xc0, 0x0f, 0x95, 0xc0, 0x0f, 0xb6, 0xc8}, {0xb9, 0x01, 0x00, 0x00, 0x00, 0x90, 0x90, 0x90}});
    }
    if (config.cinematics_4k) {
        // Frame queue capacity, decoder limits, and the Y/UV render height clamp.
        value(0x1f2d69, 1920, 3840);
        value(0x1f2d6e, 1080, 2160);
        value(0x2e1c53, 42, 51);
        value(0x2e1c67, 1920, 3840);
        value(0x2e1c71, 1088, 2160);
        value(0x1f24bb, 1080, 2160);
        value(0x1f24c0, 1080, 2160);
        // Retain two 512 KiB blocks when the compressed stream wraps; 4K access units can exceed one block.
        struct Wrap { u64 rva; u32 displacement; };
        for (const auto [rva, displacement] : {Wrap{0x1f2095, 0x0188b1e1}, Wrap{0x1f21f1, 0x0188b085}, Wrap{0x1f2cca, 0x0188a5ac}}) {
            std::vector<u8> before{0xc1, 0xe1, 0x13, 0x48, 0x8b, 0x1d};
            const auto* disp = reinterpret_cast<const u8*>(&displacement);
            before.insert(before.end(), disp, disp + 4);
            before.insert(before.end(), {0x48, 0x63, 0xf1, 0x48, 0x01, 0xde, 0xba, 0x00, 0x00, 0x08, 0x00});
            const u32 moved_displacement = displacement + 1;
            const auto* moved = reinterpret_cast<const u8*>(&moved_displacement);
            std::vector<u8> after{0x90, 0x90, 0x48, 0x8b, 0x1d};
            after.insert(after.end(), moved, moved + 4);
            after.insert(after.end(), {0x48, 0x8d, 0xb3, 0x00, 0x00, 0x90, 0x00, 0xba, 0x00, 0x00, 0x10, 0x00});
            patches.push_back({rva, std::move(before), std::move(after)});
            value(rva + 0x23, 1, 2);
            value(rva + 0x28, 0x80000, 0x100000);
        }
        value(0x1f2c07, 0x980000, 0x900000);
    }
    MemoryPatcher(eboot).Apply(patches, "game");
    if (DebugEnabled()) Log(std::format("Applied {} game patch sites: {} at {:.2f} fps; 64 manual saves", patches.size(), resolution.name, GameFrameRate(config.fps)));
}
}
