// SPDX-License-Identifier: GPL-2.0-or-later
#include "patches/hooks_internal.h"
#include "orbis/core/memory.h"
#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <mutex>
#include <stdexcept>
#include <xxhash.h>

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

using SampleColorFn = const u8*(PS4_SYSV_ABI*)(float, float, float, const u16*, u8*);
SampleColorFn original_sample_color;
const u8* PS4_SYSV_ABI SampleLightColor(float previous, float time, float key_period, const u16* track, u8* target) {
    const u8* channels = original_sample_color(previous, time, key_period, track, target);
    const u16 keys = track[2];
    if ((keys != 101 && keys != 14) || track[0] || track[1] != 2 || track[3] || track[4] || track[5] != 12)
        return channels;
    // Both portal clips share the same RGB keys. Pandora's flame clip is reused in several WADs.
    constexpr u8 rgb_channels[]{1, 3, 8, 0, 0, 7, 2, 2};
    const u64 expected = keys == 101 ? 0x076801b7801e5b2eull : 0xdca24398c4c5170dull;
    if (std::memcmp(channels, rgb_channels, sizeof(rgb_channels)) ||
        XXH3_64bits(channels + sizeof(rgb_channels), keys * 3 * sizeof(float)) != expected)
        return channels;

    auto* rgb = reinterpret_cast<float*>(target + 0x20);  // channels 8–10
    const float brightness = 0.2126f * rgb[0] + 0.7152f * rgb[1] + 0.0722f * rgb[2];
    const u32 frame = *Guest<const u32*>(0x1a780a4);
    struct Level { const u8* target; const u16* track; u32 frame; float ev; };
    static std::array<Level, 32> levels{};
    static std::mutex lock;
    std::scoped_lock hold(lock);
    auto entry = std::ranges::find(levels, target, &Level::target);
    if (!(brightness > 0.00001f)) {
        if (entry != levels.end()) *entry = {};
        return channels;
    }
    if (entry == levels.end())
        entry = std::ranges::max_element(levels, {}, [frame](const Level& s) { return s.target ? frame - s.frame : ~0u; });
    const float ev = std::log2(brightness);
    if (entry->target != target || entry->track != track || frame - entry->frame > 3) {
        *entry = {target, track, frame, ev};
    } else if (frame != entry->frame) {
        // 5 EV/s, capped to one 60 Hz step even if the game catches up after a stall.
        const float step = 5.f * std::clamp(*Guest<const float*>(0x3cdca0), 0.f, 1.f / 60.f);
        entry->ev += std::clamp(ev - entry->ev, -step, step);
        entry->frame = frame;
    }
    const float gain = std::exp2(entry->ev - ev);
    for (int c = 0; c < 3; ++c) rgb[c] *= gain;
    return channels;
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
    const auto fit_backdrop = [&](u64 vertex_offset, float center_x, float half_width, float half_height, float depth,
                                  float shift = 0.f) {
        constexpr size_t stride = 20;
        const size_t axis_offset = wider ? 0 : sizeof(float);
        if (vertex_offset < offset || vertex_offset - offset + 4 * stride > bytes.size()) return;
        auto* quad = bytes.data() + (vertex_offset - offset);
        std::array<float, 4> coordinates{};
        for (size_t i = 0; i < coordinates.size(); ++i) {
            std::array<float, 3> xyz{};
            std::memcpy(xyz.data(), quad + i * stride, sizeof(xyz));
            if (std::abs(xyz[0] - center_x) != half_width || std::abs(xyz[1]) != half_height || xyz[2] != depth) return;
            coordinates[i] = wider ? center_x + shift + (xyz[0] - center_x) * aspect_scale : xyz[1] / aspect_scale;
        }
        for (size_t i = 0; i < coordinates.size(); ++i)
            std::memcpy(quad + i * stride + axis_offset, &coordinates[i], sizeof(float));
    };
    // Widen a quad to the frame; a tiled one repeats its pattern further (its UVs follow the 4 positions).
    const auto fit_quad = [&](u64 vertex_offset, float center_x, float half_width, bool tiled) {
        constexpr size_t stride = 20, uvs = 4 * stride, uv_stride = 8;
        if (!wider || vertex_offset < offset || vertex_offset - offset + uvs + 4 * uv_stride > bytes.size()) return;
        auto* quad = bytes.data() + (vertex_offset - offset);
        std::array<float, 4> x{}, u{};
        for (size_t i = 0; i < 4; ++i) {
            std::memcpy(&x[i], quad + i * stride, sizeof(float));
            std::memcpy(&u[i], quad + uvs + i * uv_stride, sizeof(float));
            if (std::abs(x[i] - center_x) != half_width) return;
        }
        const float u_center = (std::ranges::min(u) + std::ranges::max(u)) / 2;
        for (size_t i = 0; i < 4; ++i) {
            x[i] = center_x + (x[i] - center_x) * aspect_scale, u[i] = u_center + (u[i] - u_center) * aspect_scale;
            std::memcpy(quad + i * stride, &x[i], sizeof(float));
            if (tiled) std::memcpy(quad + uvs + i * uv_stride, &u[i], sizeof(float));
        }
    };
    // Grow a quad that fills a perspective camera's 16:9 view (bounds as float bits) about its centre: the view keeps
    // its height when wider and its width when narrower.
    const auto fit_view = [&](u64 vertex_offset, u32 x0, u32 x1, u32 y0, u32 y1) {
        constexpr size_t stride = 20;
        if (vertex_offset < offset || vertex_offset - offset + 4 * stride > bytes.size()) return;
        auto* quad = bytes.data() + (vertex_offset - offset);
        std::array<std::array<u32, 2>, 4> xy{};
        for (size_t i = 0; i < 4; ++i) {
            std::memcpy(xy[i].data(), quad + i * stride, sizeof(xy[i]));
            if ((xy[i][0] != x0 && xy[i][0] != x1) || (xy[i][1] != y0 && xy[i][1] != y1)) return;
        }
        const auto f = [](u32 bits) { return std::bit_cast<float>(bits); };
        const float cx = (f(x0) + f(x1)) / 2, cy = (f(y0) + f(y1)) / 2;
        for (size_t i = 0; i < 4; ++i) {
            const std::array v{wider ? cx + (f(xy[i][0]) - cx) * aspect_scale : f(xy[i][0]),
                               wider ? f(xy[i][1]) : cy + (f(xy[i][1]) - cy) / aspect_scale};
            std::memcpy(quad + i * stride, v.data(), sizeof(v));
        }
    };
    if (shell) {
        // Fit the authored layout to the frame, including the text clipping region.
        if (wider) {
            patch(0x2db35d8, "CAM_uiCam", 0x1b0, 0x42000000, hud_width);
            // Keep the 16:9 main menu's distance from the left edge. The blood frame, the (R) and the button help move
            // by their positions (read once, at load); the logo and the menu rows by the inverse bind of their joints
            // (4x4 after the name), which the engine uses as is. The text mask, a 16:9 quad, widens to the frame.
            for (const auto& [at, name] : {std::pair<u64, std::string_view>{0x2d4e0d8, "gouiframeag"},
                                           {0x2cf2ac8, "gouilogorag"}, {0x2d4d328, "gouibuttonhelpag"}})
                patch(at, name, 0x9c, 0x43c80000, 400.f - hud_edge_offset);
            patch(0x2d45d98, "gouilogoag", 0x238, 0xc3c80000, -400.f - hud_edge_offset);
            patch(0x2d6febc, "menuItem9", 0x84, 0xc3c38c6a, -391.097f - hud_edge_offset); // the rows' root
            patch(0x2d7d1ec, "menuItem9", 0x84, 0xc3c38c6a, -391.097f - hud_edge_offset); // challenge sets
            // The submenus' headers (0x900 apart) and bodies follow, the same way.
            constexpr std::string_view headers[]{"gouichosedifficultyheaderag", "gouioptionsheaderag", "gouitreasuresheaderag",
                                                 "gouivideoheaderag", "gouicostumeselectheaderag", "gouichallengeheaderag",
                                                 "gouichallengesetheaderag", "gouistatheaderag", "gouichalsetcompheaderag",
                                                 "gouigamecompheaderag", "gouifreemodeheaderag", "gouicreatureeditheaderag"};
            for (size_t i = 0; i < std::size(headers); ++i)
                patch(0x2d46728 + i * 0x900, headers[i], 0x238, 0xc3c80000, -400.f - hud_edge_offset);
            constexpr std::string_view arrows[]{"gouivideotoparrowag",   "gouivideobottomarrowag",  "gouichalsettoparrowag",
                                                "gouichalsetbottomarrowag", "gouicostumetoparrowag", "gouicostumebottomarrowag"};
            for (size_t i = 0; i < std::size(arrows); ++i) // the scroll arrows
                patch(0x2db3ec8 + i * 0x900, arrows[i], 0x238, 0xc3c80000, -400.f - hud_edge_offset);
            for (const auto& [at, name] : {std::pair<u64, std::string_view>{0x2d5f04c, "menuItem3"}, // difficulty
                                           {0x2d6358c, "menuItem3"},                                  // treasures
                                           {0x2d81d5c, "menuItem6"},                                  // challenges
                                           {0x2d8367c, "menuItem17"},                                 // their description
                                           {0x2d8664c, "menuItem17"},                                 // and stats
                                           {0x2d95fdc, "menuItem19"},                                 // combat arena
                                           {0x2d9c6ec, "menuItem8"},                                  // its character select
                                           {0x2da1d6c, "costumeDescription4"}})
                patch(at, name, 0x84, 0xc3c80000, -400.f - hud_edge_offset);
            patch(0x2db3168, "gofxalphaag", 0x208, 0x3f800000, aspect_scale);
            patch(0x2db3168, "gofxalphaag", 0x238, 0xc3c80000, -400.f * aspect_scale);
            // The logo's lights (positions, read once): left behind, they leave it dull.
            for (const auto [at, x] : {std::pair<u64, u32>{0x2cee288, 0x43c6befa}, {0x2cee3f8, 0x43c69831},
                                       {0x2cee568, 0x43c58db2}, {0x2cee6d8, 0x43c59d71}})
                patch(at, "GroupStart", 0x9c, x, std::bit_cast<float>(x) - hud_edge_offset);
        } else
            patch(0x2d4d328, "gouibuttonhelpag", 0xa0, 0, 9.f - 9.f / aspect_scale);
        fit_backdrop(0x2d4e5c0, 400.f, 16.041595f, 9.023397f, -89.5f); // title darkening
        fit_backdrop(0x2d532a0, 400.f, 16.041595f, 9.023397f, -88.f);   // title fade
        fit_backdrop(0x2db1bd8, 400.f, 16.f, 9.f, -89.f);              // title settings backdrop
        const auto f = [](u32 bits) { return std::bit_cast<float>(bits); };
        fit_backdrop(0x2d54f30, 0.f, -f(0xc109fe02), -f(0xc09b3dc2), 0.f); // lightning flash (additive and subtractive)
        fit_backdrop(0x2d54f80, 0.f, -f(0xc109fe02), -f(0xc09b3dc2), 0.f);
        fit_backdrop(0x2d53d70, 600.f, 600.f - f(0x44116b54), -f(0xc124e82b), f(0xc288658a)); // loading screen frame
        return;
    }
    if (wider) {
        // Options from the title and the in-game pause share this camera.
        patch(0x17f6098, "CAM_HUDPauseCam", 0x1b0, 0x42000000, hud_width);
        // Their header, rows and the pause's blood frame keep the 16:9 distance from the left edge, like the title menu.
        for (const auto& [at, name] : {std::pair<u64, std::string_view>{0x1982bc8, "gopauseheader"}, {0x198a7e8, "gopausetext"}})
            patch(at, name, 0x9c, 0x43c80000, 400.f - hud_edge_offset);
        patch(0x19846e8, "gopausebg", 0x1f8, 0xc3c80000, -400.f - hud_edge_offset); // inverse bind
        // The loading icon keeps its 16:9 distance from the right edge (inverse bind of its joint).
        patch(0x17f6c38, "CAM_HUDLoading", 0x1b0, 0x42000000, hud_width);
        patch(0x1a37288, "goloadingicon", 0x278, 0xc418df0a, -611.485f + hud_edge_offset);
        for (const auto [at, x] : {std::pair<u64, u32>{0x1a36df8, 0x44182e35}, {0x1a36f68, 0x44185fcf}, {0x1a370d8, 0x4418df0a}})
            patch(at, "GroupStart", 0x9c, x, std::bit_cast<float>(x) + hud_edge_offset); // and its lights
        // The video quad is 32 by 18. Its subtitle mesh uses the same camera.
        patch(0x17f6668, "CAM_HUDMpegCam", 0x1b0, 0x42000000, hud_width);
    }
    // Pause darkening and vignette: skinned to the blood frame's joint, so they undo its shift.
    fit_backdrop(0x19842c0, 0.f, 16.f, 9.f, 0.8f, hud_edge_offset);
    fit_backdrop(0x1984330, 0.f, 16.f, 9.f, -0.5f, hud_edge_offset);
    fit_backdrop(0x198e7e8, 400.f, 16.f, 9.f, -82.f); // display settings backdrop
    fit_backdrop(0x1993680, 0.f, 16.f, 9.f, 0.f);      // brightness backdrop
    // The other screen-sized quads of the combat HUD: its fade-out, the zone report's and the pickup shards' (one of
    // the last two is the fade to black into the Power Up menu; their data is identical).
    for (const u64 quad : {0x1a39a00, 0x1977c90, 0x1a40370}) fit_backdrop(quad, 0.f, 16.f, 9.f, 0.f);
    fit_view(0x1922920, 0xc3e12a0f, 0xc3e00b57, 0x3f1e9a04, 0x3ff094b0); // Power Up popup darkening (3D scene)
    fit_backdrop(0x1994dd0, 400.f, 400.f - 380.8f, 10.8f, 0.f); // quit confirmation backdrop (38.4 by 21.6)
    fit_quad(0x1994cf0, 400.f, 16.f, true);                      // and its red key-pattern strip
    fit_quad(0x19820b0, 0.f, std::bit_cast<float>(0x41819e22u), false); // options text mask (16:9, about the joint)

    // The orthographic projection derives height from this width and the render aspect.
    patch(0x17f54f8, "CAM_HUDCombatCam", 0x1b0, 0x42000000, hud_width);
    // R_UI stores the meter parts in world space. The engine derives their local
    // transforms at attachment, so the frame and every part need the same offset.
    // The lights (GroupStart) that shade them go along: left behind, they leave them dull or dark.
    constexpr struct Anchor { u64 offset; std::string_view name; u32 original; } anchors[]{
        {0x1930b38, "GroupStart", 0xc1398b44}, // the meters' lights
        {0x1930ca8, "GroupStart", 0xc11e7122},
        {0x1930e18, "GroupStart", 0xc1af27f0},
        {0x1940298, "GroupStart", 0xc14657a8}, // the weapon icons' lights
        {0x19419b8, "GroupStart", 0xc14663f1},
        {0x1943438, "GroupStart", 0xc1471412},
        {0x1944af8, "GroupStart", 0xc1479653},
        {0x1968e68, "GroupStart", 0x41489b3d}, // the god meter's
        {0x1a37838, "GroupStart", 0x4141999a}, // the right-side button prompts'
        {0x1a379a8, "GroupStart", 0xc144e9e2}, // the left stick's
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
        // Button prompts near the sides (the centred ones stay) and the tutorial box.
        {0x19ab3f8, "gopb_squarebg", 0xc15a0000},
        {0x19ad218, "gopb_squarebtn", 0xc15a0000},
        {0x19b73c8, "gopb_squarebtnfail", 0xc15a0000},
        {0x19bc4b8, "gopb_squarebtnwin", 0xc15a0000},
        {0x19cee58, "gopb_circlebg", 0x415a0000},
        {0x19d0c78, "gopb_circlebtn", 0x415a0000},
        {0x19d5728, "gopb_circlebtnwin", 0x415a0000},
        {0x19dfd18, "gopb_circlebtnfail", 0x415a0000},
        {0x19e0808, "gopb_circlesmashbg", 0x41300000},
        {0x19e5b38, "gopb_circlesmash", 0x41300000},
        {0x19e6458, "gopb_circleholdtext", 0x4119560f},
        {0x19e6898, "gopb_leftstickbg", 0xc1300000},
        {0x19ed2b8, "gopb_leftstick", 0xc1300000},
        {0x19f14c8, "gopb_firesbgr1", 0x412fc91d},
        {0x19f1628, "gopb_firesbgl1", 0xc12fbc02},
        {0x19f28a8, "gopb_r1btnstatic", 0x41300000},
        {0x19f37a8, "gopb_r1holdtext", 0x41300000},
        {0x19f3da8, "gopb_firesbgr1b", 0x41300000},
        {0x196ff88, "gomsgdstutorial", 0xc1340000},
    };
    for (const auto& anchor : anchors) {
        const float x = std::bit_cast<float>(anchor.original);
        patch(anchor.offset, anchor.name, 0x9c, anchor.original, x + (x < 0.f ? -hud_edge_offset : hud_edge_offset));
    }
    // The combo rating and its orb bonus, beside the hit counter: on the right, though their x is negative.
    for (const auto& [at, name, x] : {std::tuple<u64, std::string_view, u32>{0x1974a98, "gohitbonus", 0xbe4ccccd},
                                      {0x1971b38, "gohitbonusorb", 0xc04ccccd}})
        patch(at, name, 0x9c, x, std::bit_cast<float>(x) + hud_edge_offset);
    // The L1/R1 mash icons are joints of gopb_l1_r1 (x at its origin): follow their fire frames to the edges.
    for (const auto& [field, x] : {std::pair<u64, u32>{0x478, 0x412fc710}, {0x4b8, 0xc12fbda4}}) {
        const float v = std::bit_cast<float>(x);
        patch(0x19f0d98, "gopb_l1_r1", field, x, v + (v < 0.f ? -hud_edge_offset : hud_edge_offset));
    }
    // The top/bottom edge flashes (gopb_trianglebg, gopb_xbg) span x = +-16.2: stretch their outer vertices to the edges.
    for (const u64 at : {0x199b528, 0x199b578, 0x199b58c, 0x199b5a0, 0x199b5c8, 0x199b618, 0x199b62c, 0x199b640,
                         0x19be5ac, 0x19be5c0, 0x19be5fc, 0x19be610}) {
        if (at < offset || at - offset + sizeof(float) > bytes.size()) continue;
        float x;
        std::memcpy(&x, bytes.data() + (at - offset), sizeof(x));
        if (std::abs(x) != std::bit_cast<float>(0x4181999au)) continue;
        x += x < 0.f ? -hud_edge_offset : hud_edge_offset;
        std::memcpy(bytes.data() + (at - offset), &x, sizeof(x));
    }
}

using ParticleNodeInitFn = void(PS4_SYSV_ABI*)(u8*, const u8*, void*, u32);
ParticleNodeInitFn original_particle_node_init;
void PS4_SYSV_ABI OnParticleNodeInit(u8* node, const u8* emitter, void* p3, u32 p4) {
    original_particle_node_init(node, emitter, p3, p4);
    const auto* desc = *reinterpret_cast<const u8* const*>(emitter + 0x40);
    if (!desc) return;
    if ((*reinterpret_cast<const u64*>(desc + 0x90) & 0x3c0000000000000ull) < 0x100000000000001ull) {
        const bool is_distortion = *reinterpret_cast<const s32*>(desc + 0xc8) == 6;
        *reinterpret_cast<u32*>(node + 0x70) = is_distortion ? 0xb : 0xd;
        *reinterpret_cast<u32*>(node + 0x80) = is_distortion ? 0xc : 0xe;
        *reinterpret_cast<u32*>(node + 0x48) = is_distortion ? 6 : 8;
    }
}

namespace Hooks {
void AddDisplayHooks(Detours& detours, const Config& config) {
    const auto& resolution = Resolutions[config.resolution];
    // The orthographic combat HUD spans 32 by 18 at 16:9. Preserve each edge's inset
    // when the horizontal span changes and keep the HUD's vertical scale.
    if (std::abs(resolution.AspectDifference()) > 9)
        hud_edge_offset = 9.f * resolution.width / resolution.height - 16.f;
    constexpr u8 sample_color[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x57, 0x41, 0x56, 0x41, 0x55, 0x41, 0x54, 0x53, 0x48, 0x83, 0xec, 0x28};
    original_sample_color = reinterpret_cast<SampleColorFn>(PrepareTrampoline(0x2c1c80, sample_color));
    detours.emplace_back(0x2c1c80, reinterpret_cast<const void*>(SampleLightColor));
    if (UseHalfResParticles(config)) {
        constexpr u8 particle_node_init[]{0x48, 0xb8, 0x01, 0x00, 0x00, 0x00, 0xff, 0xff, 0x00, 0x00, 0x48, 0x89, 0x47, 0x1c};
        original_particle_node_init = reinterpret_cast<ParticleNodeInitFn>(PrepareTrampoline(0x196f10, particle_node_init));
        detours.emplace_back(0x196f10, reinterpret_cast<const void*>(OnParticleNodeInit));
    }
    if (config.cinematics_4k) {
        constexpr u8 path[]{0x55, 0x48, 0x89, 0xe5, 0x41, 0x56, 0x53, 0x49, 0x89, 0xf6,
                            0x48, 0x89, 0xfb, 0x31, 0xc0};
        original_cinematic_path = reinterpret_cast<CinematicPathFn>(PrepareTrampoline(0x1eb770, path));
        detours.emplace_back(0x1eb770, reinterpret_cast<const void*>(CinematicPath));
    }
}

void AddDisplayPatches(Core::Module& eboot, std::vector<MemoryPatch>& patches, const Config& config) {
    // 01166003, the LUT refill's `lea rdi, [0146A5C0]; mov esi, 32; call 012C61F0`: `mov rdi, rbx (the effect);
    // mov rax, FillColorLattice; call rax`. Only callee-saved registers are live past it.
    std::vector<u8> lattice{0x48, 0x89, 0xdf, 0x48, 0xb8, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xd0, 0x66, 0x90};
    const auto lattice_target = reinterpret_cast<u64>(&FillColorLattice);
    std::memcpy(lattice.data() + 5, &lattice_target, sizeof(lattice_target));
    patches.push_back({0x166003, {0x48, 0x8d, 0x3d, 0xb6, 0x45, 0x30, 0x00, 0xbe, 0x20, 0x00, 0x00, 0x00, 0xe8, 0xdc, 0x01, 0x16, 0x00},
                       std::move(lattice)});

    if (!UseHalfResParticles(config)) return;
    void* page{};
    if (eboot.memory->MapMemory(&page, guest_base, 0x4000, Core::MemoryProt::CpuReadWrite, Core::MemoryMapFlags::NoFlags,
                                Core::VMAType::System, "gow3 particle patches"))
        throw std::runtime_error("Map particle patch stubs");
    auto* const base = static_cast<u8*>(page);
    size_t at = 0;
    auto push = [&](std::span<const u8> b) {
        std::memcpy(base + at, b.data(), b.size());
        at += b.size();
    };
    auto push_u32 = [&](u32 v) {
        std::memcpy(base + at, &v, sizeof(v));
        at += sizeof(v);
    };
    auto push_u64 = [&](u64 v) {
        std::memcpy(base + at, &v, sizeof(v));
        at += sizeof(v);
    };
    auto rel32 = [](uintptr_t end, uintptr_t target) {
        const auto d = s64(target) - s64(end);
        if (!std::in_range<s32>(d)) throw std::runtime_error("Particle patch stub out of rel32 range");
        return s32(d);
    };
    auto push_jmp = [&](u64 target_rva) {
        const s32 rel = rel32(reinterpret_cast<uintptr_t>(base + at + 5), guest_base + target_rva);
        base[at++] = 0xe9;
        push_u32(u32(rel));
    };
    auto patch_jmp = [&](u64 rva, std::vector<u8> orig, uintptr_t stub) {
        std::vector<u8> rep(orig.size(), 0x90);
        const s32 rel = rel32(guest_base + rva + 5, stub);
        rep[0] = 0xe9;
        std::memcpy(rep.data() + 1, &rel, sizeof(rel));
        patches.push_back({rva, std::move(orig), std::move(rep)});
    };

    const u64 dat_01476300 = guest_base + 0x476300;
    // Stub 1 (0x197246): keep distortion (`r12d == 6`) on full-res 0xb/0xc sorted cleanly right after ParticleBlenderPass (0x18fc...).
    const uintptr_t stub1 = reinterpret_cast<uintptr_t>(base + at);
    push(std::initializer_list<u8>{0x41, 0x83, 0xfc, 0x06});  // cmp r12d, 6
    base[at++] = 0x75;
    const size_t jne_disp = at++;
    push(std::initializer_list<u8>{
        0x41, 0xc7, 0x47, 0x70, 0x0b, 0x00, 0x00, 0x00,              // mov dword ptr [r15 + 0x70], 0xb
        0x41, 0xc7, 0x87, 0x80, 0x00, 0x00, 0x00, 0x0c, 0x00, 0x00, 0x00,  // mov dword ptr [r15 + 0x80], 0xc
        0x41, 0xc7, 0x47, 0x48, 0x06, 0x00, 0x00, 0x00,              // mov dword ptr [r15 + 0x48], 6
        0x49, 0xbd, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x00,  // movabs r13, 0x0000ffffffffffff
        0x49, 0x21, 0xc5,                                            // and r13, rax
        0x48, 0xba, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0xfc, 0x18,  // movabs rdx, 0x18fc000000000000
        0x49, 0x09, 0xd5,                                            // or r13, rdx
    });
    push_jmp(0x197391);
    base[jne_disp] = u8(at - (jne_disp + 1));
    push(std::initializer_list<u8>{0x48, 0xba});
    push_u64(dat_01476300);  // movabs rdx, &DAT_01476300
    push(std::initializer_list<u8>{
        0xb9, 0x0b, 0x00, 0x00, 0x00,  // mov ecx, 0xb
        0x41, 0x83, 0xfc, 0x07,        // cmp r12d, 7
        0x0f, 0x45, 0x0a,              // cmovne ecx, dword ptr [rdx]
    });
    push_jmp(0x197259);
    patch_jmp(0x197246,
              {0x48, 0x8d, 0x15, 0xb3, 0xf0, 0x2d, 0x00, 0xb9, 0x0b, 0x00, 0x00, 0x00, 0x41, 0x83, 0xfc, 0x07, 0x0f, 0x45, 0x0a},
              stub1);

    // Stub 2 (0x197718): keep `iVar27 = 0` when `[rdx + 0xc8] == 6` so distortion draw shader constants stay at full-res scale.
    const uintptr_t stub2 = reinterpret_cast<uintptr_t>(base + at);
    push(std::initializer_list<u8>{
        0x31, 0xc9,                          // xor ecx, ecx
        0x83, 0xba, 0xc8, 0x00, 0x00, 0x00, 0x06,  // cmp dword ptr [rdx + 0xc8], 6
        0x74, 0x0c,                          // je +12 (skip movabs rax + mov ecx, [rax])
        0x48, 0xb8,                          // movabs rax, &DAT_01476300
    });
    push_u64(dat_01476300);
    push(std::initializer_list<u8>{0x8b, 0x08});  // mov ecx, dword ptr [rax]
    push_jmp(0x197721);
    patch_jmp(0x197718, {0x48, 0x8d, 0x05, 0xe1, 0xeb, 0x2d, 0x00, 0x8b, 0x08}, stub2);

    // NOP CS scene grab call (`call FUN_01196b50`) at 0x19850c: Option A resolves 0xb on GPU right before applying distortion.
    patches.push_back({0x19850c, {0xe8, 0x3f, 0xe6, 0xff, 0xff}, {0x90, 0x90, 0x90, 0x90, 0x90}});

    if (eboot.memory->Protect(reinterpret_cast<uintptr_t>(page), 0x4000, Core::MemoryProt::CpuRead | Core::MemoryProt::CpuExec))
        throw std::runtime_error("Protect particle patch stubs");
}
} // namespace Hooks
} // namespace Gow3
