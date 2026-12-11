// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later
// SDR-to-HDR10 mapping based on AjncSystem's Shadow of the Colossus PC port.
// https://github.com/AjncSystem/ShadowOfTheColossus-PC/commit/ac8fa3b4af
// Adapted via SpartanPort 6c97aa8 (post_process.frag, overlay_hdr.frag, and spartanport_graphics.h).

#include "present/hdr.h"
#include "gpu/shaders/gcn_translator.h"
#include "main/config.h"
#include "main/host.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <array>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#include <icm.h>
#endif

namespace Gow3::Hdr {
namespace {
constexpr double pq_m1 = 0.1593017578125, pq_m2 = 78.84375, pq_c1 = 0.8359375, pq_c2 = 18.8515625, pq_c3 = 18.6875;

double EncodePq(double nits) {
    const double p = std::pow(std::clamp(nits / 10000.0, 0.0, 1.0), pq_m1);
    return std::pow((pq_c1 + pq_c2 * p) / (1.0 + pq_c3 * p), pq_m2);
}

double DecodePq(double pq) {
    const double p = std::pow(std::clamp(pq, 0.0, 1.0), 1.0 / pq_m2);
    return 10000.0 * std::pow(std::max(p - pq_c1, 0.0) / (pq_c2 - pq_c3 * p), 1.0 / pq_m1);
}

// SMPTE ST 2084 transfer function and the BT.2087 Rec.709 to Rec.2020 matrix.
constexpr char shader_pq[] = R"(
const float pq_m1 = 0.1593017578125, pq_m2 = 78.84375, pq_c1 = 0.8359375, pq_c2 = 18.8515625, pq_c3 = 18.6875;
const mat3 to2020 = mat3(0.6274, 0.0691, 0.0164,
                         0.3293, 0.9195, 0.0880,
                         0.0433, 0.0114, 0.8956);
vec3 pq_encode(vec3 nits) {
    vec3 p = pow(clamp(nits / 10000.0, 0.0, 1.0), vec3(pq_m1));
    return pow((pq_c1 + pq_c2 * p) / (1.0 + pq_c3 * p), vec3(pq_m2));
}
)";
#ifdef _WIN32
// Peak nits from the MHC2 tag of a Windows HDR calibration profile (ICC, big-endian, S15Fixed16 nits).
std::optional<double> CalibrationPeak(const std::vector<std::uint8_t>& icc) {
    constexpr std::uint32_t mhc2 = 0x4D484332;  // 'MHC2'
    const auto u32 = [&](std::size_t at) {
        return (std::uint32_t(icc[at]) << 24) | (std::uint32_t(icc[at + 1]) << 16) | (std::uint32_t(icc[at + 2]) << 8) | icc[at + 3];
    };
    if (icc.size() < 132) return std::nullopt;
    for (std::size_t tag = 132, n = u32(128); n-- && tag + 12 <= icc.size(); tag += 12) {
        const std::size_t at = u32(tag + 4);
        if (u32(tag) == mhc2 && at + 20 <= icc.size() && u32(at) == mhc2) return std::int32_t(u32(at + 16)) / 65536.0;
    }
    return std::nullopt;
}

// Peak of the calibration profile that Windows associates with the window's monitor, if one exists.
std::optional<double> CalibratedPeak(SDL_Window* window) {
    using WcsDefaultProfile = BOOL(WINAPI*)(WCS_PROFILE_MANAGEMENT_SCOPE, PCWSTR, COLORPROFILETYPE, COLORPROFILESUBTYPE, DWORD, DWORD, LPWSTR);
    static const auto wcs_default_profile = reinterpret_cast<WcsDefaultProfile>(GetProcAddress(LoadLibraryW(L"mscms.dll"), "WcsGetDefaultColorProfile"));
    const auto hwnd = static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr));
    MONITORINFOEXW info{};
    info.cbSize = sizeof(info);
    if (!wcs_default_profile || !hwnd || !GetMonitorInfoW(MonitorFromWindow(hwnd, MONITOR_DEFAULTTONEAREST), &info)) return std::nullopt;
    // The association is keyed by the monitor's class-instance key (...\Class\{4d36e96e-...}\000N), not by \\.\DISPLAYn.
    DISPLAY_DEVICEW monitor{};
    monitor.cb = sizeof(monitor);
    wchar_t name[MAX_PATH]{};
    if (!EnumDisplayDevicesW(info.szDevice, 0, &monitor, 0) ||
        !wcs_default_profile(WCS_PROFILE_MANAGEMENT_SCOPE_CURRENT_USER, monitor.DeviceKey, CPT_ICC, CPST_EXTENDED_DISPLAY_COLOR_MODE, 0, sizeof(name), name)) {
        return std::nullopt;
    }
    wchar_t dir[MAX_PATH]{};
    GetSystemWindowsDirectoryW(dir, MAX_PATH);
    std::ifstream file(std::wstring(dir) + L"\\System32\\spool\\drivers\\color\\" + name, std::ios::binary);
    return CalibrationPeak(std::vector<std::uint8_t>((std::istreambuf_iterator<char>(file)), {}));
}
#endif
}

bool DisplayAllowsHdr(SDL_Window* window) {
    const auto properties = SDL_GetWindowProperties(window);
    if (SDL_GetBooleanProperty(properties, SDL_PROP_WINDOW_HDR_ENABLED_BOOLEAN, false)) return true;
#ifdef _WIN32
    // SDL can report zero headroom with Windows HDR on when SDR white reaches the display's peak.
    const float white = SDL_GetFloatProperty(properties, SDL_PROP_WINDOW_SDR_WHITE_LEVEL_FLOAT, 1.f);
    return std::isfinite(white) && white > 1.f;
#elif defined(__linux__)
    // SDL's X11 backend does not report HDR. Gamescope advertises it through the Vulkan surface formats.
    const char* driver = SDL_GetCurrentVideoDriver();
    const char* gamescope = SDL_getenv("GAMESCOPE_WAYLAND_DISPLAY");
    return driver && std::strcmp(driver, "x11") == 0 && gamescope && *gamescope;
#else
    return false;
#endif
}

std::optional<Output> Select(SDL_Window* window, const Config& config, std::span<const VkSurfaceFormatKHR> formats) {
    if (!config.hdr) return std::nullopt;
    if (!DisplayAllowsHdr(window)) {
        Log("HDR10 unavailable: the window's display has no active HDR output; using SDR");
        return std::nullopt;
    }
    for (auto packing : {VK_FORMAT_A2B10G10R10_UNORM_PACK32, VK_FORMAT_A2R10G10B10_UNORM_PACK32}) {
        const auto candidate = std::ranges::find_if(formats, [packing](const VkSurfaceFormatKHR& f) {
            return f.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT && f.format == packing;
        });
        if (candidate == formats.end()) continue;
        Output hdr{*candidate, float(config.hdr_paper_white), float(config.hdr_peak), 0.f};
        const char* source = "config";
#ifdef _WIN32
        // Windows reports white in scRGB's 80-nit units. Wayland's ratio can use another reference.
        if (config.hdr_auto) {
            const auto properties = SDL_GetWindowProperties(window);
            const auto reported = [](float x) { return std::isfinite(x) && x > 1.f ? double(x) : 1.0; };
            const double white = reported(SDL_GetFloatProperty(properties, SDL_PROP_WINDOW_SDR_WHITE_LEVEL_FLOAT, 1.f)) * 80.0;
            const double headroom = reported(SDL_GetFloatProperty(properties, SDL_PROP_WINDOW_HDR_HEADROOM_FLOAT, 1.f));
            if (config.hdr_auto_paper_white && (white > 80.0 || headroom > 1.0)) hdr.paper_white = float(std::round(std::clamp(white, 80.0, 500.0)));
            if (headroom > 1.0) {
                hdr.peak = float(std::round(std::clamp(white * headroom, 400.0, 10000.0)));
                source = "Windows";
            }
            // The calibration profile holds the peak the user measured; it overrides the EDID-based value.
            if (const auto calibrated = CalibratedPeak(window)) {
                hdr.peak = float(std::clamp(*calibrated, 400.0, 10000.0));
                source = "calibration profile";
            }
        }
#endif
        // Source top is 1.25x the display peak, so the BT.2390 shoulder rolls highlights into the peak.
        hdr.highlight_gain = std::min(1.25f * hdr.peak, 10000.f) / hdr.paper_white;
        Log(std::format("HDR10 enabled: paper white {:.0f} nits, peak {:.0f} nits ({})", hdr.paper_white, hdr.peak, source));
        return hdr;
    }
    Log("HDR10 unavailable: Vulkan exposes no 10-bit Rec.2020 PQ surface format; using SDR");
    return std::nullopt;
}

// Boost highlights in linear light, then apply the BT.2390 shoulder to the brightest channel in PQ.
// One scale factor per pixel preserves hue. With this knee the Hermite shoulder reduces to 1 - (1 - t)^3.
std::string GameShader(const Output& hdr) {
    const double source_pq = EncodePq(hdr.paper_white * hdr.highlight_gain);
    return std::string(shader_pq) + std::format(
        "const float paper_white = {:.1f}, highlight_gain = {:.6f}, source_pq = {:.9f}, max_lum = {:.9f};\n",
        hdr.paper_white, hdr.highlight_gain, source_pq, EncodePq(hdr.peak) / source_pq) + R"(
float pq_decode(float pq) {
    float p = pow(pq, 1.0 / pq_m2);
    return 10000.0 * pow(max(p - pq_c1, 0.0) / (pq_c2 - pq_c3 * p), 1.0 / pq_m1);
}
void main() {
    vec3 lin = pow(clamp(filtered(uv).rgb, 0.0, 1.0), vec3(gamma * 2.2));
    float brightest = max(lin.r, max(lin.g, lin.b));
    float t = smoothstep(0.6, 1.0, brightest);
    float boost = paper_white * (1.0 + (highlight_gain - 1.0) * t * t);
    vec3 nits = lin * boost;
    if (max_lum < 1.0) {
        const float knee = 1.5 * max_lum - 0.5;
        float peak = brightest * boost;
        float e = min(pq_encode(vec3(peak)).r / source_pq, 1.0);
        if (e > knee) {
            float rest = (1.0 - e) / (1.0 - knee);
            float shoulder = max_lum - (max_lum - knee) * rest * rest * rest;
            nits *= pq_decode(shoulder * source_pq) / peak;
        }
    }
    color = vec4(pq_encode(to2020 * nits), 1.0);
}
)";
}

VkShaderModuleCreateInfo OverlayShader(const Output& hdr) {
    // The ImGui backend retains the create info. The swapchain color space and paper white are fixed at startup.
    static const auto spirv = [paper_white = hdr.paper_white] {
        const auto shader = std::string(R"(#version 450
layout(location = 0) out vec4 color;
layout(set = 0, binding = 0) uniform texture2D ui_texture;
layout(set = 1, binding = 0) uniform sampler ui_sampler;
layout(location = 0) in struct { vec4 Color; vec2 UV; } ui;
)") + shader_pq + std::format("const float paper_white = {:.1f};\n", paper_white) + R"(
void main() {
    vec4 sdr = ui.Color * texture(sampler2D(ui_texture, ui_sampler), ui.UV);
    vec3 lin = pow(clamp(sdr.rgb, 0.0, 1.0), vec3(2.2));
    color = vec4(pq_encode(to2020 * (lin * paper_white)), sdr.a);
}
)";
        Gcn::Compiler compiler;
        std::string error;
        auto code = compiler.Spirv(shader, shaderc_fragment_shader, error);
        if (code.empty()) throw std::runtime_error("HDR10 overlay shader: " + error);
        return code;
    }();
    return {.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
            .codeSize = spirv.size() * sizeof(spirv[0]), .pCode = spirv.data()};
}

void DecodeCapture(const Output& hdr, const std::uint8_t* pixels, std::span<std::uint8_t> rgba) {
    static const auto nits = [] {
        std::array<float, 1024> lut{};
        for (size_t i = 0; i < lut.size(); ++i) lut[i] = float(DecodePq(double(i) / 1023.0));
        return lut;
    }();
    const double source_pq = EncodePq(hdr.paper_white * hdr.highlight_gain);
    const double max_lum = EncodePq(hdr.peak) / source_pq;
    const double knee = 1.5 * max_lum - 0.5;
    const double knee_nits = max_lum < 1.0 ? DecodePq(knee * source_pq) : hdr.peak;
    const bool red_first = hdr.format.format == VK_FORMAT_A2B10G10R10_UNORM_PACK32;
    const auto sdr = [&](float value) {
        const float linear = std::clamp(value / hdr.paper_white, 0.f, 1.f);
        return std::uint8_t(std::pow(linear, 1.f / 2.2f) * 255.f + 0.5f);
    };
    for (size_t i = 0; i < rgba.size(); i += 4) {
        std::uint32_t packed;
        std::memcpy(&packed, pixels + i, sizeof(packed));
        const float r = nits[(packed >> (red_first ? 0 : 20)) & 1023];
        const float g = nits[(packed >> 10) & 1023];
        const float b = nits[(packed >> (red_first ? 20 : 0)) & 1023];
        float r709 = 1.6605f * r - 0.5876f * g - 0.0728f * b;
        float g709 = -0.1246f * r + 1.1329f * g - 0.0083f * b;
        float b709 = -0.0182f * r - 0.1006f * g + 1.1187f * b;
        const float brightest = std::max({r709, g709, b709});
        if (max_lum < 1.0 && brightest > knee_nits) {
            const double e = EncodePq(brightest) / source_pq;
            const double rest = std::cbrt(std::clamp((max_lum - e) / (max_lum - knee), 0.0, 1.0));
            const float gain = float(DecodePq((1.0 - (1.0 - knee) * rest) * source_pq) / brightest);
            r709 *= gain, g709 *= gain, b709 *= gain;
        }
        rgba[i] = sdr(r709), rgba[i + 1] = sdr(g709), rgba[i + 2] = sdr(b709), rgba[i + 3] = 255;
    }
}
}
