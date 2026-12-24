// SPDX-License-Identifier: GPL-2.0-or-later
#include "present/screenshot.h"
#include <SDL3/SDL.h>
#include <chrono>
#include <ctime>
#include <filesystem>
#include <format>
#include <optional>
#include <string>
#include <thread>
#include <vector>
#include "main/host.h"
#include "orbis/common/path_util.h"

namespace Gow3::Screenshot {
namespace {
std::atomic<int> saving{0};

SDL_PixelFormat PixelFormat(VkFormat format) {
    switch (format) {
    case VK_FORMAT_B8G8R8A8_UNORM: case VK_FORMAT_B8G8R8A8_SRGB: return SDL_PIXELFORMAT_XRGB8888;
    case VK_FORMAT_R8G8B8A8_UNORM: case VK_FORMAT_R8G8B8A8_SRGB: return SDL_PIXELFORMAT_XBGR8888;
    case VK_FORMAT_A2R10G10B10_UNORM_PACK32: return SDL_PIXELFORMAT_XRGB2101010;
    case VK_FORMAT_A2B10G10R10_UNORM_PACK32: return SDL_PIXELFORMAT_XBGR2101010;
    default: return SDL_PIXELFORMAT_UNKNOWN;
    }
}

std::filesystem::path NewFile() {
    const auto now = std::chrono::system_clock::now();
    std::tm t{};
    LocalTime(t, std::chrono::system_clock::to_time_t(now));
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count() % 1000;
    return PortDirectory() / PortDir::Screenshots / std::format("GOW3-{:04}{:02}{:02}_{:02}{:02}{:02}-{:03}.png",
        t.tm_year + 1900, t.tm_mon + 1, t.tm_mday, t.tm_hour, t.tm_min, t.tm_sec, ms);
}

void Save(const std::filesystem::path& path, VkExtent2D size, SDL_PixelFormat format, std::vector<std::uint8_t> pixels,
          const std::optional<Hdr::Output>& hdr) {
    if (hdr) {
        std::vector<std::uint8_t> rgba(pixels.size());
        Hdr::DecodeCapture(*hdr, pixels.data(), rgba);
        pixels = std::move(rgba), format = SDL_PIXELFORMAT_XBGR8888;
    }
    std::error_code error;
    std::filesystem::create_directories(path.parent_path(), error);
    const std::string name = Common::FS::PathToUTF8String(path);
    auto* source = SDL_CreateSurfaceFrom(int(size.width), int(size.height), format, pixels.data(), int(size.width * 4));
    auto* rgb = source ? SDL_ConvertSurface(source, SDL_PIXELFORMAT_RGB24) : nullptr;
    const bool saved = rgb && SDL_SavePNG(rgb, name.c_str());
    Log(saved ? std::format("Screenshot: {}", name) : std::format("Screenshot failed: {} ({})", name, SDL_GetError()));
    SDL_DestroySurface(rgb);
    SDL_DestroySurface(source);
}
} // namespace

void Take(VkExtent2D size, VkFormat format, const void* pixels, const Hdr::Output* hdr) {
    if (!wanted.exchange(false)) return;
    const auto sdl_format = PixelFormat(format);
    if (!pixels || sdl_format == SDL_PIXELFORMAT_UNKNOWN)
        return Log(std::format("Screenshot failed: the presented image cannot be read (format {})", int(format)));
    const auto* bytes = static_cast<const std::uint8_t*>(pixels);
    saving.fetch_add(1);
    std::thread([path = NewFile(), size, sdl_format, copy = std::vector(bytes, bytes + size_t(size.width) * size.height * 4),
                 hdr = hdr ? std::optional(*hdr) : std::nullopt]() mutable {
        Save(path, size, sdl_format, std::move(copy), hdr);
        saving.fetch_sub(1);
        saving.notify_all();
    }).detach();
}

void Finish() {
    while (const int left = saving.load()) saving.wait(left);
}
} // namespace Gow3::Screenshot
