// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string>
#include <string_view>
#include <utility>

namespace Gow3 {
enum class DisplayMode { Windowed, Borderless, Fullscreen };
enum class VSync { Fifo, Mailbox, Off }; // swapchain present mode
enum class AntiAliasing { None, Cmaa2, Faaa, Smaa, SmaaFaaa, Dlaa, Dlss, Fsr };  // SMAA and temporal AA run in the renderer. CMAA2 and FAAA run in the presenter.
enum class UpscaleQuality { Quality, Balanced, Performance, UltraPerformance, NativeAA };
enum class DlssPreset { Default, E, J, K, L, M };  // NGX render presets; Default lets the driver pick per mode
// NVSDK_NGX_DLSS_Hint_Render_Preset values for DlssPreset.
inline constexpr int NgxPresets[]{0, 5, 10, 11, 12, 13};
enum class ScalingFilter { Bilinear, Fsr1 };
enum class ShaderRecompilation { Sync, Async };
enum class ShaderMechanism { Jit, Aot };
enum class PromptStyle { Auto, PlayStation, Xbox, PC };
// Base video arena in the stock eboot is 0x50000000 (1280 MiB), high byte 0x50.
// The arena size is encoded in units of 16 MiB.
// Extra DMEM is aligned strictly 1:1 with the additional video memory requested over base.
inline constexpr unsigned BaseVideoArenaHighByte = 0x50;
inline constexpr unsigned BaseVideoArenaMb = BaseVideoArenaHighByte * 16; // 1280 MiB

inline constexpr unsigned CalculateExtraDmemMb(unsigned arena_high_byte) {
    return arena_high_byte > BaseVideoArenaHighByte ? (arena_high_byte - BaseVideoArenaHighByte) * 16 : 0;
}

enum class AspectRatio { Wide, Tall, Ultrawide, SuperUltrawide, Standard, Classic };
inline constexpr std::string_view AspectRatioNames[]{"16:9", "16:10", "21:9", "32:9", "4:3", "5:4"};

struct Resolution {
    std::string_view name;
    int width, height;
    AspectRatio aspect = AspectRatio::Wide;
    constexpr int AspectDifference() const { return width * 9 - height * 16; }
};
inline constexpr auto Resolutions = std::to_array<Resolution>({
    {"854x480", 854, 480},
    {"1280x720", 1280, 720},
    {"1366x768", 1366, 768},
    {"1600x900", 1600, 900},
    {"1920x1080", 1920, 1080},
    {"2560x1440", 2560, 1440},
    {"3200x1800", 3200, 1800},
    {"3840x2160", 3840, 2160},
    {"5120x2880", 5120, 2880},
    {"1280x800", 1280, 800, AspectRatio::Tall},
    {"1440x900", 1440, 900, AspectRatio::Tall},
    {"1680x1050", 1680, 1050, AspectRatio::Tall},
    {"1920x1200", 1920, 1200, AspectRatio::Tall},
    {"2560x1600", 2560, 1600, AspectRatio::Tall},
    {"2880x1800", 2880, 1800, AspectRatio::Tall},
    {"3840x2400", 3840, 2400, AspectRatio::Tall},
    {"5120x3200", 5120, 3200, AspectRatio::Tall},
    {"2560x1080", 2560, 1080, AspectRatio::Ultrawide},
    {"3440x1440", 3440, 1440, AspectRatio::Ultrawide},
    {"3840x1600", 3840, 1600, AspectRatio::Ultrawide},
    {"5120x2160", 5120, 2160, AspectRatio::Ultrawide},
    {"3840x1080", 3840, 1080, AspectRatio::SuperUltrawide},
    {"5120x1440", 5120, 1440, AspectRatio::SuperUltrawide},
    {"7680x2160", 7680, 2160, AspectRatio::SuperUltrawide},
    {"1024x768", 1024, 768, AspectRatio::Standard},
    {"1280x960", 1280, 960, AspectRatio::Standard},
    {"1440x1080", 1440, 1080, AspectRatio::Standard},
    {"1600x1200", 1600, 1200, AspectRatio::Standard},
    {"1920x1440", 1920, 1440, AspectRatio::Standard},
    {"2048x1536", 2048, 1536, AspectRatio::Standard},
    {"2560x1920", 2560, 1920, AspectRatio::Standard},
    {"3200x2400", 3200, 2400, AspectRatio::Standard},
    {"4096x3072", 4096, 3072, AspectRatio::Standard},
    {"1280x1024", 1280, 1024, AspectRatio::Classic},
    {"1600x1280", 1600, 1280, AspectRatio::Classic},
    {"2560x2048", 2560, 2048, AspectRatio::Classic},
});
inline constexpr unsigned NativeResolution =
    unsigned(std::ranges::find(Resolutions, std::string_view("1920x1080"), &Resolution::name) - Resolutions.begin());
inline constexpr std::array<unsigned, 3> MsaaLevels{1, 2, 4};
inline constexpr std::array<unsigned, 4> AnisotropyLevels{0, 4, 8, 16}; // 0 keeps the game's samplers
inline constexpr std::array<unsigned, 7> SharpnessLevels{0, 25, 40, 55, 70, 85, 100}; // percent of RCAS's maximum; FSR's own scale starts at 25
inline constexpr std::array<unsigned, 6> DamageScales{25, 50, 100, 200, 500, 1000};
struct FrameRate {
    int nominal;
    std::string_view name;
};
inline constexpr std::array<FrameRate, 8> FrameRates{{
    {30, "29.97"}, {40, "39.96"}, {60, "59.94"}, {120, "119.88"},
    {144, "143.86"}, {180, "179.82"}, {240, "239.76"}, {480, "479.52"},
}};
// Match the eboot's original 0x426fc28f float, including its rounding.
inline constexpr float GameFrameRate(int nominal) { return 59.94f * (static_cast<float>(nominal) / 60.f); }
inline constexpr std::int64_t FramePeriodNs(int nominal) {
    return std::llround(1'000'000'000.0 / GameFrameRate(nominal));
}
struct Config {
    unsigned resolution = NativeResolution; // index into Resolutions
    int fps = 60;                           // nominal FrameRates selection; actual rate is GameFrameRate(fps)
    unsigned anisotropy = 0;
    unsigned msaa = 2;
    bool skip_intro = false;
    bool skip_videos = true;                // cinematics can be skipped with X
    bool cinematics_4k = false;
    DisplayMode display_mode = DisplayMode::Borderless;
    bool vrr = false;                       // full screen: the display at its highest refresh rate
    VSync vsync = VSync::Fifo;
    bool nvidia_reflex = false;
    bool hdr = false;
    bool hdr_auto = true;                   // use the luminance reported by Windows
    bool hdr_auto_paper_white = true;       // with hdr_auto, paper white follows Windows' SDR content brightness
    unsigned hdr_paper_white = 200;          // nits
    unsigned hdr_peak = 1000;                // nits
    AntiAliasing anti_aliasing = AntiAliasing::None;
    UpscaleQuality dlss_quality = UpscaleQuality::Quality;
    UpscaleQuality fsr_quality = UpscaleQuality::Quality;
    DlssPreset dlss_preset = DlssPreset::M;  // live (Extras): Preset K shows a grid in dark areas
    std::string fsr_version = "auto";        // live (Extras): an FSR SDK provider version name, or auto
    unsigned sharpness = 0;                 // live (Extras): SharpnessLevels, on the 3D scene
    ScalingFilter scaling_filter = ScalingFilter::Bilinear;
    ShaderRecompilation shader_recompilation = ShaderRecompilation::Async;
    ShaderMechanism shader_mechanism = ShaderMechanism::Aot;
    bool lazy_aot = true;                   // AOT builds a fixed quarter of all WAD variants per eligible launch
    PromptStyle controller_prompts = PromptStyle::Auto;
    bool keep_mouse_cursor_hidden = false;
    unsigned vibration = 100;               // 0..100 controller vibration strength percentage
    bool mute_in_background = false;
    bool controller_in_background = false;
    bool cheat_infinite_health = false;
    bool cheat_infinite_magic = false;
    bool cheat_infinite_item = false;
    bool cheat_infinite_rage = false;
    bool cheat_max_red_orbs = false;
    bool cheat_infinite_double_jumps = false;
    bool cheat_unlock_chaos = false;
    bool cheat_auto_qte = false;
    bool balanced_rage = false;
    bool cut_combos = false;                // the Cut Content section
    bool cut_specials = false;
    bool cut_blast = false;
    unsigned cheat_damage_dealt = 100;      // DamageScales, percent
    unsigned cheat_damage_taken = 100;
    bool motion_blur = true;
    bool depth_of_field = true;
    bool bloom = true;
    bool lighter_particles = true;
};
// Temporal AA takes a single-sampled scene. Keep the saved MSAA choice for other modes.
inline constexpr bool UsesNgx(const Config& c) { return c.anti_aliasing == AntiAliasing::Dlaa || c.anti_aliasing == AntiAliasing::Dlss; }
inline constexpr bool UsesTemporalAA(const Config& c) { return UsesNgx(c) || c.anti_aliasing == AntiAliasing::Fsr; }
inline constexpr bool Upscales(const Config& c) {
    return c.anti_aliasing == AntiAliasing::Dlss || (c.anti_aliasing == AntiAliasing::Fsr && c.fsr_quality != UpscaleQuality::NativeAA);
}
inline constexpr unsigned EffectiveMsaa(const Config& c) { return UsesTemporalAA(c) ? 1 : c.msaa; }
// The size the guest renders at: the output (configured) resolution scaled down for DLSS or FSR,
// each side rounded to an even number. Integer ratios so VideoArenaHighByte stays constexpr.
inline constexpr std::pair<unsigned, unsigned> RenderSize(const Config& c) {
    unsigned num = 1, den = 1;
    if (Upscales(c)) {
        const bool fsr = c.anti_aliasing == AntiAliasing::Fsr;
        switch (fsr ? c.fsr_quality : c.dlss_quality) {
            case UpscaleQuality::Balanced: num = fsr ? 10 : 29, den = fsr ? 17 : 50; break;
            case UpscaleQuality::Performance: num = 1, den = 2; break;
            case UpscaleQuality::UltraPerformance: num = 1, den = 3; break;
            case UpscaleQuality::Quality: num = 2, den = 3; break;
            case UpscaleQuality::NativeAA: break;
        }
    }
    const Resolution& r = Resolutions[c.resolution];
    const auto even = [num, den](unsigned v) {
        const unsigned scaled = (v * num + den / 2) / den, rounded = scaled & ~1u;
        return rounded ? rounded : 2u;
    };
    return {even(unsigned(r.width)), even(unsigned(r.height))};
}
// NVSDK_NGX_PerfQuality_Value for the selected mode (DLAA is its native-resolution value).
inline int NgxPerfQuality(const Config& c) {
    if (c.anti_aliasing == AntiAliasing::Dlaa) return 5;
    switch (c.dlss_quality) {
        case UpscaleQuality::Balanced: return 1;
        case UpscaleQuality::Performance: return 0;
        case UpscaleQuality::UltraPerformance: return 3;
        case UpscaleQuality::Quality: return 2;
        case UpscaleQuality::NativeAA: return 5;
    }
    return 5;
}
// MSAA above the game's 2x grows its two color targets and its depth/stencil (4 + 4 + 4 + 1 bytes a sample) inside the
// Video Arena, and the texture heap (the arena's largest free block - 256 MiB) loses them: at 2160p 4x it fell to 768 MiB
// and streaming overflowed it, so failed allocations left textures sharing one block (#97). Those bytes go back here.
// Streaming also overflowed the per-resolution heap at 2160p 1x (banded floor normal maps) until 256 MiB more were added:
// headroom in proportion to the frame's pixels, 256 MiB at 3840x2160 (about 32 bytes a pixel).
inline constexpr unsigned VideoArenaHighByte(const Config& c) {
    // The guest's targets are render-sized (below the output resolution under DLSS) at the effective MSAA.
    const auto [render_w, render_h] = RenderSize(c);
    constexpr auto pixels_1080p = 1920ull * 1080, pixels_4k = 3840ull * 2160;
    constexpr auto span = pixels_4k - pixels_1080p;
    const auto pixels = static_cast<unsigned long long>(render_w) * render_h;
    // Keep the 1080p floor and grow at the rate of the original 1080p and 4K presets.
    const auto above_1080p = pixels > pixels_1080p ? pixels - pixels_1080p : 0;
    const auto arena = 0x70 + ((0x8e - 0x70) * above_1080p + span - 1) / span;
    const auto msaa_levels = EffectiveMsaa(c);
    const auto msaa = msaa_levels > 2 ? 13 * pixels * (msaa_levels - 2) : 0;
    // Reserve another 128 MiB at every resolution for the title-menu corruption test.
    const auto headroom = (128ull << 20) + (256ull << 20) * pixels / pixels_4k;
    return unsigned(arena + ((msaa + headroom + (16ull << 20) - 1) >> 24));
}
// The arena size is patched in as one byte (16 MiB units): every preset must fit at the highest MSAA (about 17 MP).
static_assert([] {
    for (unsigned i = 0; i < Resolutions.size(); ++i)
        if (Config c{.resolution = i, .msaa = MsaaLevels.back()}; VideoArenaHighByte(c) > 0xff) return false;
    return true;
}(), "a resolution preset overflows the Video Arena");
Config LoadConfig(const std::filesystem::path& path);
void SaveMenuConfig(const std::filesystem::path& path, const Config& config);
void SaveExtrasConfig(const std::filesystem::path& path, const Config& config);
}
