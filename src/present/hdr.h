// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <vulkan/vulkan.h>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

struct SDL_Window;

namespace Gow3 {
struct Config;

namespace Hdr {
struct Output {
    VkSurfaceFormatKHR format;
    float paper_white;
    float peak;
    float highlight_gain;  // Source top = paper_white * highlight_gain; set by Select.
};

bool DisplayAllowsHdr(SDL_Window* window);
std::optional<Output> Select(SDL_Window* window, const Config& config, std::span<const VkSurfaceFormatKHR> formats);
std::string GameShader(const Output& hdr);
VkShaderModuleCreateInfo OverlayShader(const Output& hdr);
void DecodeCapture(const Output& hdr, const std::uint8_t* pixels, std::span<std::uint8_t> rgba);
}
}
