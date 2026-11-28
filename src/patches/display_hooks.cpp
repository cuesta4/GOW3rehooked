// SPDX-License-Identifier: GPL-2.0-or-later
#include "patches/hooks_internal.h"
#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <mutex>
#include <unordered_map>

namespace Gow3 {
namespace {
using namespace Hooks;

float hud_edge_offset;

using CinematicPathFn = char*(PS4_SYSV_ABI*)(const char*, char*, int, u64);
CinematicPathFn original_cinematic_path;
char* PS4_SYSV_ABI CinematicPath(const char* name, char* output, int size, u64 flags) {
    if (name && (flags & 0x80) && !(flags & 0x40) && CompareCaseInsensitive(name, "OPENINGINT.BSF") == 0)
        name = "4K/OPENINGINT_nomos8k_30.0fps_3840x2160.bsf";
    return original_cinematic_path(name, output, size, flags);
}

// Reuse each half of the color-correction LUT while its worker inputs stay identical.
void PS4_SYSV_ABI FillColorLattice(const u8* effect) {
    static struct { u64 lut; u8 block[0xe0]; } filled[2];
    const u64 base = *reinterpret_cast<const u64*>(effect + 0x1c0), lut = *reinterpret_cast<const u64*>(effect + 0x160);
    const auto* block = *reinterpret_cast<const u8* const*>(effect + 0x1b8);
    auto& half = filled[(lut - base) >> 17 & 1];
    const bool kept = half.lut == lut && !std::memcmp(half.block, block, sizeof(half.block));
    half.lut = lut, std::memcpy(half.block, block, sizeof(half.block));
    Guest<u8(PS4_SYSV_ABI*)(void*, s32)>(0x2c61f0)(Guest<void*>(0x46a5c0), kept ? 0 : 32);
}

// 011B6E60: the frame's light array (DAT_025c4810: base +0x180, count +0x174; 0x50 bytes per light, color and intensity at
// +0x20, the light object at +0x40), rebuilt from the light objects 60 times a second; every mesh copies its lights from
// it (FUN_012135e0). Some lights flicker by animation clip, jumping between dark and bright (the portal's and Pandora's
// torch's blue light, ~40% RMS around their average: harsh on the eyes). A light seen turning around 3+ times within
// ~0.6 s with a 20%+ swing is marked for good: its swing around its 2 s average is capped to 25% RMS and every rise and
// fall eased over ~100 ms. Gentle flicker and the flashes and fades of other lights pass unchanged.
using LightArrayFn = void(PS4_SYSV_ABI*)(uintptr_t);
LightArrayFn original_light_array;
void PS4_SYSV_ABI BuildLightArray(uintptr_t lights) {
    original_light_array(lights);
    struct Light { float mean[4], mid[4], out[4], level, average, var, turns; s32 trend; u32 seen; bool harsh; };
    static std::unordered_map<uintptr_t, Light> state;
    static std::mutex lock;
    static u32 pass;
    static auto last = std::chrono::steady_clock::now();
    std::scoped_lock hold(lock);
    const auto now = std::chrono::steady_clock::now();
    const float dt = std::min(std::chrono::duration<float>(now - last).count(), 0.1f);  // a pause or a load: as one step
    last = now, ++pass;
    const auto rate = [dt](float tau) { return 1 - std::exp(-dt / tau); };
    // The swing is measured over ~3 s, so a calm stretch doesn't let the next jump through. The ease: two low-passes in a
    // row (S-shaped, no sudden start), 10-90% in 3.36 time constants.
    const float slow = rate(2), spread = rate(3), ease = rate(0.1f / 3.36f), decay = std::exp(-dt / 0.6f);
    auto* record = *reinterpret_cast<u8**>(lights + 0x180);
    for (u32 i = 0, n = *reinterpret_cast<const u32*>(lights + 0x174); i < n; ++i, record += 0x50) {
        auto* color = reinterpret_cast<float*>(record + 0x20);
        const float level = color[3] * (color[0] + color[1] + color[2]);
        auto [it, fresh] = state.try_emplace(*reinterpret_cast<const uintptr_t*>(record + 0x40));
        Light& s = it->second;
        if (fresh) {
            for (float* v : {s.mean, s.mid, s.out}) std::copy_n(color, 4, v);
            s.level = s.average = level, s.seen = pass;
            continue;
        }
        // Turns of the intensity (a rise after a fall or the reverse), fading over ~0.6 s: a flicker keeps several.
        const float d = level - s.level;
        s.level = level, s.seen = pass, s.turns *= decay;
        if (const s32 trend = std::abs(d) > 1e-3f * std::max(std::abs(level), 1e-3f) ? (d > 0 ? 1 : -1) : 0) {
            if (s.trend && trend != s.trend) s.turns += 1;
            s.trend = trend;
        }
        s.average += (level - s.average) * slow;
        s.var += ((level - s.average) * (level - s.average) - s.var) * spread;
        const float swing = std::sqrt(s.var) / std::max(std::abs(s.average), 1e-6f);
        s.harsh |= s.turns >= 3 && swing > 0.2f;  // marked for good: its next jump eased too
        const float k = s.harsh ? ease : 1, gain = s.harsh ? std::min(0.25f / std::max(swing, 1e-6f), 1.f) : 1;
        for (int c = 0; c < 4; ++c) {
            s.mean[c] += (color[c] - s.mean[c]) * slow;
            s.mid[c] += (s.mean[c] + (color[c] - s.mean[c]) * gain - s.mid[c]) * k, color[c] = s.out[c] += (s.mid[c] - s.out[c]) * k;
        }
    }
    // Lights gone for ~1 s forgotten; marked ones after ~1 min, so a flickering light out of view stays marked.
    if (pass % 1024 == 0) std::erase_if(state, [](const auto& e) { return e.second.seen + (e.second.harsh ? 4096 : 64) < pass; });
}
} // namespace

void PatchAspectAssets(std::string_view path, u64 offset, std::span<u8> bytes) {
    if (hud_edge_offset == 0.f) return;
    const bool shell = path == "/app0/EXEC/WAD/PS4_LE/SHELL.WAD";
    if (!shell && path != "/app0/EXEC/WAD/PS4_LE/R_UI.WAD") return;
    const float hud_width = 32.f + 2.f * hud_edge_offset;
    const float aspect_scale = hud_width / 32.f;
    const bool wider = hud_edge_offset > 0.f;
    const auto patch = [&](u64 name_offset, std::string_view name, u64 field_offset, u32 original, float value) {
        if (name_offset < offset || name_offset - offset + field_offset + sizeof(value) > bytes.size()) return;
        auto* record = bytes.data() + (name_offset - offset);
        if (std::memcmp(record, name.data(), name.size()) || record[name.size()] != 0) return;
        u32 current;
        std::memcpy(&current, record + field_offset, sizeof(current));
        if (current == original) std::memcpy(record + field_offset, &value, sizeof(value));
    };
    // Match the fullscreen quads to the orthographic bounds of their camera.
    const auto fit_backdrop = [&](u64 vertex_offset, float center_x, float half_width, float half_height, float depth) {
        constexpr size_t stride = 20;
        const size_t axis_offset = wider ? 0 : sizeof(float);
        if (vertex_offset < offset || vertex_offset - offset + 4 * stride > bytes.size()) return;
        auto* quad = bytes.data() + (vertex_offset - offset);
        std::array<float, 4> coordinates{};
        for (size_t i = 0; i < coordinates.size(); ++i) {
            std::array<float, 3> xyz{};
            std::memcpy(xyz.data(), quad + i * stride, sizeof(xyz));
            if (std::abs(xyz[0] - center_x) != half_width || std::abs(xyz[1]) != half_height || xyz[2] != depth) return;
            coordinates[i] = wider ? center_x + (xyz[0] - center_x) * aspect_scale : xyz[1] / aspect_scale;
        }
        for (size_t i = 0; i < coordinates.size(); ++i)
            std::memcpy(quad + i * stride + axis_offset, &coordinates[i], sizeof(float));
    };
    if (shell) {
        // Fit the authored layout to the frame, including the text clipping region.
        if (wider)
            patch(0x2db35d8, "CAM_uiCam", 0x1b0, 0x42000000, hud_width);
        else
            patch(0x2d4d328, "gouibuttonhelpag", 0xa0, 0, 9.f - 9.f / aspect_scale);
        fit_backdrop(0x2d4e5c0, 400.f, 16.041595f, 9.023397f, -89.5f); // title darkening
        fit_backdrop(0x2d532a0, 400.f, 16.041595f, 9.023397f, -88.f);   // title fade
        fit_backdrop(0x2db1bd8, 400.f, 16.f, 9.f, -89.f);              // title settings backdrop
        return;
    }
    if (wider) {
        // Options from the title and the in-game pause share this camera.
        patch(0x17f6098, "CAM_HUDPauseCam", 0x1b0, 0x42000000, hud_width);
        // The video quad is 32 by 18. Its subtitle mesh uses the same camera.
        patch(0x17f6668, "CAM_HUDMpegCam", 0x1b0, 0x42000000, hud_width);
    }
    fit_backdrop(0x19842c0, 0.f, 16.f, 9.f, 0.8f);   // pause darkening and vignette
    fit_backdrop(0x1984330, 0.f, 16.f, 9.f, -0.5f);
    fit_backdrop(0x198e7e8, 400.f, 16.f, 9.f, -82.f); // display settings backdrop
    fit_backdrop(0x1993680, 0.f, 16.f, 9.f, 0.f);      // brightness backdrop

    // The orthographic projection derives height from this width and the render aspect.
    patch(0x17f54f8, "CAM_HUDCombatCam", 0x1b0, 0x42000000, hud_width);
    // R_UI stores the meter parts in world space. The engine derives their local
    // transforms at attachment, so the frame and every part need the same offset.
    constexpr struct Anchor { u64 offset; std::string_view name; u32 original; } anchors[]{
        {0x1930fc8, "goblmainmeter", 0xc143a090},
        {0x19316b8, "goblhealthmeter", 0xc132a29c},
        {0x1932558, "goblhealthmeterfill", 0xc132a29c},
        {0x1933748, "goblhealthfxdrain", 0xc132a29c},
        {0x1935ab8, "goblhealthfxdrainex", 0xc132a29c},
        {0x1937a78, "goblhealthmeterupgrade", 0xc1311eb8},
        {0x1938038, "goblmagicmeter", 0xc132a29c},
        {0x1938ed8, "goblmagicmeterfill", 0xc132a29c},
        {0x193a0b8, "goblmagicfxdrain", 0xc132a29c},
        {0x193c428, "goblmagicfxdrainex", 0xc132a29c},
        {0x193ca18, "goblmagicmeterupgrade", 0xc1311eb8},
        {0x193cb78, "goblitemmeter", 0xc132a29c},
        {0x193da18, "goblitemmeterfill", 0xc132a29c},
        {0x193ebe8, "goblitemfxdrain", 0xc132a29c},
        {0x193f058, "goblitemmeterupgrade", 0xc1311eb8},
        {0x1940448, "goblwepiconwhip", 0xc143a090},
        {0x1941b68, "goblwepiconhook", 0xc143a090},
        {0x19435e8, "goblwepiconblade", 0xc143a090},
        {0x1944ca8, "goblwepiconcestus", 0xc143a090},
        {0x1945a78, "goorbcounter", 0xc12d0000},
        {0x1947c38, "goorbcounterfx", 0xc1351eb8},
        {0x1969018, "gogodmeter", 0x41489b3d},
        {0x19738a8, "gohitcounter", 0x41480000},
        {0x1976398, "gohitcounterfx", 0x41480000},
    };
    for (const auto& anchor : anchors) {
        const float x = std::bit_cast<float>(anchor.original);
        patch(anchor.offset, anchor.name, 0x9c, anchor.original, x + (x < 0.f ? -hud_edge_offset : hud_edge_offset));
    }
}

namespace Hooks {
void AddDisplayHooks(Detours& detours, const Config& config) {
    const auto& resolution = Resolutions[config.resolution];
    // The orthographic combat HUD spans 32 by 18 at 16:9. Preserve each edge's inset
    // when the horizontal span changes and keep the HUD's vertical scale.
    if (std::abs(resolution.AspectDifference()) > 9)
        hud_edge_offset = 9.f * resolution.width / resolution.height - 16.f;
    constexpr u8 light_array[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x50, 0x49, 0x89, 0xfe};
    original_light_array = reinterpret_cast<LightArrayFn>(PrepareTrampoline(0x1b6e60, light_array));
    detours.emplace_back(0x1b6e60, reinterpret_cast<const void*>(BuildLightArray));
    if (config.cinematics_4k) {
        constexpr u8 path[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x49, 0x89, 0xf6,
                            0x48, 0x89, 0xfb, 0x31, 0xc0};
        original_cinematic_path = reinterpret_cast<CinematicPathFn>(PrepareTrampoline(0x1eb770, path));
        detours.emplace_back(0x1eb770, reinterpret_cast<const void*>(CinematicPath));
    }
}

void AddDisplayPatches(std::vector<MemoryPatch>& patches) {
    // 01166003, the LUT refill's `lea rdi, [0146A5C0]; mov esi, 32; call 012C61F0`: `mov rdi, rbx (the effect);
    // mov rax, FillColorLattice; call rax`. Only callee-saved registers are live past it.
    std::vector<u8> lattice{0x48, 0x89, 0xdf, 0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xd0, 0x66, 0x90};
    const auto lattice_target = reinterpret_cast<u64>(&FillColorLattice);
    std::memcpy(lattice.data() + 5, &lattice_target, sizeof(lattice_target));
    patches.push_back({0x166003, {0x48, 0x8d, 0x3d, 0xb6, 0x45, 0x30, 0x00, 0xbe, 0x20, 0x00, 0x00, 0x00, 0xe8, 0xdc, 0x01, 0x16, 0x00},
                       std::move(lattice)});
}
} // namespace Hooks
} // namespace Gow3
