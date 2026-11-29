// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <string_view>

namespace Gow3 {
enum class DisplayMode { Windowed, Borderless, Fullscreen };
enum class VSync { Fifo, Mailbox, Off }; // swapchain present mode
enum class AntiAliasing { None, Cmaa2, Faaa };
enum class ScalingFilter { Bilinear, Fsr1 };
enum class ShaderRecompilation { Sync, Async };
enum class ShaderMechanism { Jit, Aot };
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
    {"480p", 854, 480},
    {"720p", 1280, 720},
    {"1366x768", 1366, 768},
    {"900p", 1600, 900},
    {"1080p", 1920, 1080},
    {"1440p", 2560, 1440},
    {"1800p", 3200, 1800},
    {"2160p", 3840, 2160},
    {"1280x800", 1280, 800, AspectRatio::Tall},
    {"1440x900", 1440, 900, AspectRatio::Tall},
    {"1680x1050", 1680, 1050, AspectRatio::Tall},
    {"1920x1200", 1920, 1200, AspectRatio::Tall},
    {"2560x1600", 2560, 1600, AspectRatio::Tall},
    {"2560x1080", 2560, 1080, AspectRatio::Ultrawide},
    {"3440x1440", 3440, 1440, AspectRatio::Ultrawide},
    {"3840x1600", 3840, 1600, AspectRatio::Ultrawide},
    {"5120x2160", 5120, 2160, AspectRatio::Ultrawide},
    {"3840x1080", 3840, 1080, AspectRatio::SuperUltrawide},
    {"5120x1440", 5120, 1440, AspectRatio::SuperUltrawide},
    {"1280x960", 1280, 960, AspectRatio::Standard},
    {"1440x1080", 1440, 1080, AspectRatio::Standard},
    {"1920x1440", 1920, 1440, AspectRatio::Standard},
    {"2048x1536", 2048, 1536, AspectRatio::Standard},
    {"2560x1920", 2560, 1920, AspectRatio::Standard},
    {"1280x1024", 1280, 1024, AspectRatio::Classic},
});
inline constexpr unsigned NativeResolution = 4;
inline constexpr std::array<unsigned, 3> MsaaLevels{1, 2, 4};
inline constexpr std::array<unsigned, 4> AnisotropyLevels{0, 4, 8, 16}; // 0 keeps the game's samplers
struct FrameRate {
    int nominal;
    std::string_view name;
};
inline constexpr std::array<FrameRate, 6> FrameRates{{
    {30, "29.97"}, {40, "39.96"}, {60, "59.94"}, {120, "119.88"}, {240, "239.76"}, {480, "479.52"},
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
    bool hdr_auto = true;                   // match the display's luminance when reported
    unsigned hdr_paper_white = 200;          // nits
    unsigned hdr_peak = 1000;                // nits
    AntiAliasing anti_aliasing = AntiAliasing::None;
    ScalingFilter scaling_filter = ScalingFilter::Bilinear;
    ShaderRecompilation shader_recompilation = ShaderRecompilation::Async;
    ShaderMechanism shader_mechanism = ShaderMechanism::Aot;
    bool lazy_aot = true;                   // AOT builds a fixed quarter of all WAD variants per eligible launch
    unsigned vibration = 100;               // 0..100 controller vibration strength percentage
    bool cheat_infinite_health = false;
    bool cheat_infinite_magic = false;
    bool cheat_infinite_item = false;
    bool cheat_infinite_rage = false;
    bool cheat_max_red_orbs = false;
    bool cheat_infinite_double_jumps = false;
    bool cheat_unlock_chaos = false;
    bool cheat_auto_qte = false;
    bool remove_motion_blur = false;
    bool remove_dof_spartan = false;
};
// MSAA above the game's 2x grows its two color targets and its depth/stencil (4 + 4 + 4 + 1 bytes a sample) inside the
// Video Arena, and the texture heap (the arena's largest free block - 256 MiB) loses them: at 2160p 4x it fell to 768 MiB
// and streaming overflowed it, so failed allocations left textures sharing one block (#97). Those bytes go back here.
// Streaming also overflowed the per-resolution heap at 2160p 1x (banded floor normal maps) until 256 MiB more were added:
// headroom in proportion to the frame's pixels, 256 MiB at 3840x2160 (about 32 bytes a pixel).
inline constexpr unsigned VideoArenaHighByte(const Config& c) {
    const Resolution& r = Resolutions[c.resolution];
    constexpr auto pixels_1080p = 1920ull * 1080, pixels_4k = 3840ull * 2160;
    constexpr auto span = pixels_4k - pixels_1080p;
    const auto pixels = static_cast<unsigned long long>(r.width) * r.height;
    // Keep the 1080p floor and grow at the rate of the original 1080p and 4K presets.
    const auto above_1080p = pixels > pixels_1080p ? pixels - pixels_1080p : 0;
    const auto arena = 0x70 + ((0x8e - 0x70) * above_1080p + span - 1) / span;
    const auto msaa = c.msaa > 2 ? 13 * pixels * (c.msaa - 2) : 0;
    // Reserve another 128 MiB at every resolution for the title-menu corruption test.
    const auto headroom = (128ull << 20) + (256ull << 20) * pixels / pixels_4k;
    return unsigned(arena + ((msaa + headroom + (16ull << 20) - 1) >> 24));
}
Config LoadConfig(const std::filesystem::path& path);
void SaveMenuConfig(const std::filesystem::path& path, const Config& config);
void SaveExtrasConfig(const std::filesystem::path& path, const Config& config);
}
