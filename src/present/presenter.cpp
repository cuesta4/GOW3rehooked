// SPDX-License-Identifier: GPL-2.0-or-later
#include "present/presenter.h"
#include "present/hdr.h"
#include "present/presentation_timing.h"
#include "present/screenshot.h"
#include "present/splash.h"
#include "present/window.h"
#include <SDL3/SDL.h>
#include <backends/imgui_impl_vulkan.h>
#include <algorithm>
#include <array>
#include <condition_variable>
#include <deque>
#include <format>
#include <functional>
#include <mutex>
#include <span>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>
#include "orbis/common/thread.h"
#include "ui/imgui_core.h"
#include "gpu/gpu_thread.h"
#include "gpu/vk_gpu.h"
#include "main/host.h"
#include "debug/debug.h"
#include "debug/latency_probe.h"
#include "debug/live_frame.h"
#include "gpu/device.h"
#include "gpu/shaders/gcn_translator.h"
#ifdef _WIN32
#include <windows.h>
#include <vulkan/vulkan_win32.h>
#endif

namespace Gow3::Presenter {
namespace {
using Vulkan::Check;
struct Scaled { VkImage image{}; VkDeviceMemory memory{}; VkImageView view{}; VkExtent2D size{}; VkFormat format{}; bool in_general{}; };
struct Buffer { VkBuffer buffer{}; VkDeviceMemory memory{}; VkDeviceSize size{}; };
struct CmaaState { Scaled edges, heads, output; std::array<Buffer, 5> buffers; };
struct Frame { VkCommandBuffer cmd; VkFence fence; VkSemaphore acquired; VkImageView game{}, linear{}; VkImage game_image{}; VkFormat game_format{}; std::vector<Scaled> scaled; CmaaState cmaa; Scaled faaa; bool probed{}; };
SDL_Window* window;
VkDevice device;
VkQueue queue;
Gpu::PresentationQueue* presentation;
std::mutex& PresentMutex() { return presentation ? presentation->present_mutex : Vulkan::QueueMutex(); }
VkSurfaceFormatKHR format;
std::optional<Hdr::Output> hdr;
std::atomic<bool> display_allows_hdr{};
VkPresentModeKHR present_mode = VK_PRESENT_MODE_FIFO_KHR;
VkSwapchainKHR swapchain{};
VkFence fifo_available{};
VkExtent2D extent{};
std::atomic<VkExtent2D> window_size{};
VkExtent2D swapchain_window_size{};
std::vector<VkImage> images;
std::vector<VkImageView> views;
std::vector<VkSemaphore> rendered; // per swapchain image: reused only after that image is acquired again
VkCommandPool pool;
std::array<Frame, 2> frames;
u32 frame_index;
std::mutex flip_mutex;
std::condition_variable_any flip_cv;
constexpr std::chrono::nanoseconds kRedrawWait = std::chrono::milliseconds(16);
std::chrono::nanoseconds flip_wait = kRedrawWait;  // for the game's next flip while it flips: past a late frame
struct PendingFlip {
    u64 address{};
    bool bgra{};
    u64 frame_id{};
    bool cinematic{};
    u64 work{};
    s64 flip_time{};
    std::function<void()> on_submitted;
};
struct CompleteGuard {
    std::function<void()> fn;
    void Fire() {
        if (auto f = std::exchange(fn, {})) f();
    }
    ~CompleteGuard() { Fire(); }
};
bool redraw{}, presenter_running{};
std::deque<PendingFlip> flip_queue;
u32 remake_retries{};
std::atomic<PresentationTiming*> timing{};
u64 present_id{};
bool swapchain_wait2{};  // the swapchain was created for VK_KHR_present_id2/present_wait2
bool reflex_requested{};
// Exclusive full screen state; always false off Windows.
bool exclusive_mode{}, exclusive_held{}, exclusive_lost{};
#ifdef _WIN32
// Borderless and Exclusive display modes (VK_EXT_full_screen_exclusive, application controlled): exclusive access is held while
// the window has the input focus and released when it loses it, so Alt+Tab and overlay windows get the composed desktop back
// (composed, the NVIDIA DXGI layer copies every frame). Windowed never goes exclusive (the NVIDIA native present method
// otherwise makes a full-screen window exclusive by itself).
// Lost (taken away by the driver, e.g. on Alt+Tab): NVIDIA then fails every acquire with it until it is taken again, so no
// frames are drawn meanwhile. Refused: composed for the rest of the run (retrying it left the screen black).
bool exclusive_remade{};
PFN_vkAcquireFullScreenExclusiveModeEXT acquire_exclusive;
PFN_vkReleaseFullScreenExclusiveModeEXT release_exclusive;
#endif
std::atomic<u64> rendered_frame{};
std::atomic<float> output_gamma{1.f};  // sceVideoOutAdjustColor: the game's brightness option
thread_local u64 render_frame{};
u64 display; // guest address of the flipped display buffer
bool display_bgra; // its memory order (VideoOut A8R8G8B8), held as is by the renderer's RGBA image
bool display_cinematic;
u64 display_work; // the renderer's submit that drew it
std::jthread thread;
// The scaling pass: the display buffer's image is sampled through a view and drawn as a full-screen triangle into the
// letterboxed area of the swapchain image (no blit, no copies, one barrier).
VkSampler sampler;
VkDescriptorSetLayout set_layout;
VkPipelineLayout pipeline_layout;
VkPipeline pipeline;
VkPipeline probe_pipeline;
VkQueryPool probe_queries;
VkDescriptorSetLayout filter_set;
VkPipelineLayout filter_layout;
VkPipeline easu_pipeline;
VkPipeline lanczos_h_pipeline;
VkPipeline faaa_pipeline;
VkDescriptorSetLayout cmaa_set;
VkPipelineLayout cmaa_layout;
std::array<VkPipeline, 4> cmaa_pipelines;
ScalingFilter scaling;
AntiAliasing anti_aliasing;
PFN_vkCmdPushDescriptorSetKHR push_descriptor;
constexpr u32 easu_spv[]{
#include "easu_spv.inc"
};
constexpr u32 cmaa0_spv[]{
#include "cmaa2_0_spv.inc"
};
constexpr u32 cmaa1_spv[]{
#include "cmaa2_1_spv.inc"
};
constexpr u32 cmaa2_spv[]{
#include "cmaa2_2_spv.inc"
};
constexpr u32 cmaa3_spv[]{
#include "cmaa2_3_spv.inc"
};
constexpr u32 faaa_spv[]{
#include "faaa_spv.inc"
};

u32 DeviceMemoryType(u32 bits) {
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(Vulkan::Get().physical, &props);
    for (u32 i = 0; i < props.memoryTypeCount; ++i)
        if ((bits >> i & 1) && (props.memoryTypes[i].propertyFlags & VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)) return i;
    throw std::runtime_error("No device-local memory type for presentation filter");
}

struct ScreenStage { VkBuffer buf{}; VkDeviceMemory mem{}; u8* ptr{}; VkDeviceSize size{}; };
ScreenStage screen_stage{};
bool swapchain_can_copy = false;

u32 HostMemoryType(u32 bits) {
    VkPhysicalDeviceMemoryProperties props{};
    vkGetPhysicalDeviceMemoryProperties(Vulkan::Get().physical, &props);
    const VkMemoryPropertyFlags cached = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT | VK_MEMORY_PROPERTY_HOST_CACHED_BIT;
    const VkMemoryPropertyFlags basic = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    for (const VkMemoryPropertyFlags want : {cached, basic})
        for (u32 i = 0; i < props.memoryTypeCount; ++i)
            if ((bits >> i & 1) && (props.memoryTypes[i].propertyFlags & want) == want) return i;
    return ~0u;
}

bool EnsureScreenStage(VkDeviceSize bytes) {
    if (!bytes) return false;
    if (screen_stage.ptr && screen_stage.size >= bytes) return true;
    if (screen_stage.ptr) vkUnmapMemory(device, screen_stage.mem);
    if (screen_stage.buf) vkDestroyBuffer(device, screen_stage.buf, nullptr);
    if (screen_stage.mem) vkFreeMemory(device, screen_stage.mem, nullptr);
    screen_stage = {};
    const VkBufferCreateInfo ci{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = bytes, .usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT};
    if (vkCreateBuffer(device, &ci, nullptr, &screen_stage.buf) != VK_SUCCESS) return false;
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(device, screen_stage.buf, &req);
    const u32 type = HostMemoryType(req.memoryTypeBits);
    if (type == ~0u) {
        vkDestroyBuffer(device, screen_stage.buf, nullptr);
        screen_stage = {};
        return false;
    }
    const VkMemoryAllocateInfo ai{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = type};
    if (vkAllocateMemory(device, &ai, nullptr, &screen_stage.mem) != VK_SUCCESS ||
        vkBindBufferMemory(device, screen_stage.buf, screen_stage.mem, 0) != VK_SUCCESS ||
        vkMapMemory(device, screen_stage.mem, 0, bytes, 0, reinterpret_cast<void**>(&screen_stage.ptr)) != VK_SUCCESS ||
        !screen_stage.ptr) {
        if (screen_stage.buf) vkDestroyBuffer(device, screen_stage.buf, nullptr);
        if (screen_stage.mem) vkFreeMemory(device, screen_stage.mem, nullptr);
        screen_stage = {};
        return false;
    }
    screen_stage.size = bytes;
    return true;
}

void FreeScaled(Scaled& s) {
    if (s.view) vkDestroyImageView(device, s.view, nullptr);
    if (s.image) vkDestroyImage(device, s.image, nullptr);
    if (s.memory) vkFreeMemory(device, s.memory, nullptr);
    s = {};
}

void ResizeScaled(Scaled& s, VkExtent2D size, VkFormat image_format = VK_FORMAT_R8G8B8A8_UNORM,
                  VkImageUsageFlags usage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT) {
    if (s.view && s.size.width == size.width && s.size.height == size.height && s.format == image_format) return;
    FreeScaled(s);
    const VkImageCreateInfo info{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO, .imageType = VK_IMAGE_TYPE_2D,
        .format = image_format, .extent = {size.width, size.height, 1}, .mipLevels = 1, .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT, .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = usage, .sharingMode = VK_SHARING_MODE_EXCLUSIVE};
    Check(vkCreateImage(device, &info, nullptr, &s.image), "Create presentation filter image");
    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(device, s.image, &req);
    const VkMemoryAllocateInfo allocation{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size, .memoryTypeIndex = DeviceMemoryType(req.memoryTypeBits)};
    Check(vkAllocateMemory(device, &allocation, nullptr, &s.memory), "Allocate presentation filter image");
    Check(vkBindImageMemory(device, s.image, s.memory, 0), "Bind presentation filter image");
    const VkImageViewCreateInfo view{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = s.image,
        .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = info.format,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    Check(vkCreateImageView(device, &view, nullptr, &s.view), "Create presentation filter image view");
    s.size = size, s.format = image_format;
}

// True when the buffer was (re)created.
bool ResizeBuffer(Buffer& b, VkDeviceSize size) {
    if (b.buffer && b.size == size) return false;
    if (b.buffer) vkDestroyBuffer(device, b.buffer, nullptr);
    if (b.memory) vkFreeMemory(device, b.memory, nullptr);
    b = {};
    const VkBufferCreateInfo info{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO, .size = size,
        .usage = VK_BUFFER_USAGE_STORAGE_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT};
    Check(vkCreateBuffer(device, &info, nullptr, &b.buffer), "Create CMAA2 buffer");
    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(device, b.buffer, &req);
    const VkMemoryAllocateInfo allocation{.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO, .allocationSize = req.size,
        .memoryTypeIndex = DeviceMemoryType(req.memoryTypeBits)};
    Check(vkAllocateMemory(device, &allocation, nullptr, &b.memory), "Allocate CMAA2 buffer");
    Check(vkBindBufferMemory(device, b.buffer, b.memory, 0), "Bind CMAA2 buffer");
    b.size = size;
    return true;
}

void ComputeBarrier(VkCommandBuffer cmd, VkPipelineStageFlags2 dst) {
    const VkMemoryBarrier2 memory{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, .dstStageMask = dst,
        .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT |
                         VK_ACCESS_2_SHADER_SAMPLED_READ_BIT |
                         ((dst & VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT) ? VK_ACCESS_2_INDIRECT_COMMAND_READ_BIT : 0)};
    const VkDependencyInfo dependency{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &memory};
    vkCmdPipelineBarrier2(cmd, &dependency);
}

// CMAA2 bindings: 0 the linear input, 1 the edges, 5 the list heads and 8 the output are images, the rest the working buffers.
constexpr VkDescriptorType CmaaType(u32 binding) {
    return binding == 0 ? VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE : binding == 1 || binding == 5 || binding == 8 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE
                                                                                                         : VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
}

// CMAA2 in linear color without copies: the passes read the display buffer's sRGB view (decoded on fetch), EdgesColor2x2CS
// writes every pixel re-encoded into the output and DeferredColorApply2x2CS blends the edge pixels there in place.
VkImageView ApplyCmaa(Frame& frame, VkExtent2D size) {
    auto& c = frame.cmaa;
    ResizeScaled(c.output, size);
    ResizeScaled(c.edges, {(size.width + 1) / 2, size.height}, VK_FORMAT_R8_UINT);
    ResizeScaled(c.heads, {(size.width + 1) / 2, (size.height + 1) / 2}, VK_FORMAT_R32_UINT);
    const VkDeviceSize pixels = VkDeviceSize(size.width) * size.height;
    const VkDeviceSize sizes[]{std::max<VkDeviceSize>(4, pixels), std::max<VkDeviceSize>(4, (pixels + 3) / 6 * 4),
                               std::max<VkDeviceSize>(8, pixels / 2 * 8), 64, 16};
    bool fresh = false; // a new control buffer: zeroed once, ComputeDispatchArgsCS resets its counters after each use
    for (size_t i = 0; i < c.buffers.size(); ++i) fresh |= ResizeBuffer(c.buffers[i], sizes[i]) && i == 3;
    if (fresh) vkCmdFillBuffer(frame.cmd, c.buffers[3].buffer, 0, 64, 0);
    VkImageMemoryBarrier2 transitions[3]{};
    u32 transition_count = 0;
    Scaled* images[]{&c.output, &c.edges, &c.heads};
    for (Scaled* img : images) {
        if (img->in_general) continue;
        img->in_general = true;
        transitions[transition_count++] = {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
            .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = img->image,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    }
    const VkMemoryBarrier2 filled{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT,
        .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
        .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
    if (transition_count || fresh) {
        const VkDependencyInfo before{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = fresh, .pMemoryBarriers = &filled,
                                      .imageMemoryBarrierCount = transition_count, .pImageMemoryBarriers = transitions};
        vkCmdPipelineBarrier2(frame.cmd, &before);
    }
    // One layout for the four passes: the set is pushed once and stays bound across their pipelines.
    VkDescriptorImageInfo image_info[9]{};
    image_info[0] = {VK_NULL_HANDLE, frame.linear, VK_IMAGE_LAYOUT_GENERAL};
    image_info[1] = {VK_NULL_HANDLE, c.edges.view, VK_IMAGE_LAYOUT_GENERAL};
    image_info[5] = {VK_NULL_HANDLE, c.heads.view, VK_IMAGE_LAYOUT_GENERAL};
    image_info[8] = {VK_NULL_HANDLE, c.output.view, VK_IMAGE_LAYOUT_GENERAL};
    VkDescriptorBufferInfo buffer_info[9]{};
    VkWriteDescriptorSet writes[9]{};
    for (u32 i = 0, index = 0; i < 9; ++i) {
        const VkDescriptorType type = CmaaType(i);
        const bool image = type != VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;
        if (!image) buffer_info[i] = {c.buffers[index++].buffer, 0, VK_WHOLE_SIZE};
        writes[i] = {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = i, .descriptorCount = 1, .descriptorType = type,
                     .pImageInfo = image ? &image_info[i] : nullptr, .pBufferInfo = image ? nullptr : &buffer_info[i]};
    }
    push_descriptor(frame.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cmaa_layout, 0, 9, writes);
    // x == 0: the indirect arguments ComputeDispatchArgsCS wrote.
    const auto dispatch = [&](u32 pass, u32 x, u32 y, VkPipelineStageFlags2 next = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT) {
        vkCmdBindPipeline(frame.cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cmaa_pipelines[pass]);
        if (x) vkCmdDispatch(frame.cmd, x, y, 1);
        else vkCmdDispatchIndirect(frame.cmd, c.buffers[4].buffer, 0);
        ComputeBarrier(frame.cmd, next);
    };
    constexpr VkPipelineStageFlags2 args = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_DRAW_INDIRECT_BIT;
    dispatch(0, (size.width + 27) / 28, (size.height + 27) / 28);
    dispatch(1, 2, 1, args);
    dispatch(2, 0, 0);
    dispatch(1, 1, 2, args);
    dispatch(3, 0, 0, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);
    return c.output.view;
}

void BindFilter(VkCommandBuffer cmd, VkPipeline filter, VkImageView source, Scaled& image) {
    if (!image.in_general) {
        image.in_general = true;
        const VkImageMemoryBarrier2 transition{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, .dstAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_GENERAL, .image = image.image,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        const VkDependencyInfo before{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &transition};
        vkCmdPipelineBarrier2(cmd, &before);
    }
    const VkDescriptorImageInfo desc[2]{{sampler, source, VK_IMAGE_LAYOUT_GENERAL}, {VK_NULL_HANDLE, image.view, VK_IMAGE_LAYOUT_GENERAL}};
    const VkWriteDescriptorSet writes[2]{
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &desc[0]},
        {.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 1, .descriptorCount = 1, .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, .pImageInfo = &desc[1]}};
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, filter);
    push_descriptor(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, filter_layout, 0, 2, writes);
}

VkImageView ApplyFaaa(Frame& frame, VkExtent2D size) {
    ResizeScaled(frame.faaa, size);
    // FAAA uses encoded luma, so read the same UNORM view as the scalers.
    BindFilter(frame.cmd, faaa_pipeline, frame.game, frame.faaa);
    vkCmdDispatch(frame.cmd, (size.width + 15) / 16, (size.height + 15) / 16, 1);
    ComputeBarrier(frame.cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT);
    return frame.faaa.view;
}

VkImageView Upscale(Frame& frame, VkImageView source, VkExtent2D input, VkExtent2D output) {
    u32 stage = 0;
    for (; input.width < output.width || input.height < output.height; ++stage) {
        if (stage == frame.scaled.size()) frame.scaled.emplace_back();
        const VkExtent2D next{std::min(output.width, input.width * 2), std::min(output.height, input.height * 2)};
        auto& image = frame.scaled[stage];
        ResizeScaled(image, next);
        BindFilter(frame.cmd, easu_pipeline, source, image);
        const float x = float(input.width), y = float(input.height), ox = float(next.width), oy = float(next.height);
        const float constants[16]{x / ox, y / oy, .5f * x / ox - .5f, .5f * y / oy - .5f,
                                  1.f / x, 1.f / y, 1.f / x, -1.f / y, -1.f / x, 2.f / y, 1.f / x, 2.f / y, 0.f, 4.f / y, 0.f, 0.f};
        vkCmdPushConstants(frame.cmd, filter_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(constants), constants);
        vkCmdDispatch(frame.cmd, (next.width + 15) / 16, (next.height + 15) / 16, 1);
        const bool more = next.width < output.width || next.height < output.height;
        const VkMemoryBarrier2 memory{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
            .dstStageMask = more ? VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT : VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
            .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
        const VkDependencyInfo after{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &memory};
        vkCmdPipelineBarrier2(frame.cmd, &after);
        source = image.view, input = next;
    }
    for (size_t i = stage; i < frame.scaled.size(); ++i) FreeScaled(frame.scaled[i]);
    frame.scaled.resize(stage);
    return source;
}

VkImageView DownscaleX(Frame& frame, VkImageView source, VkExtent2D input, u32 out_width) {
    if (frame.scaled.empty()) frame.scaled.emplace_back();
    for (size_t i = 1; i < frame.scaled.size(); ++i) FreeScaled(frame.scaled[i]);
    frame.scaled.resize(1);
    auto& image = frame.scaled[0];
    ResizeScaled(image, {out_width, input.height}, VK_FORMAT_R16G16B16A16_SFLOAT);
    BindFilter(frame.cmd, lanczos_h_pipeline, source, image);
    const int params[3]{int(input.width), int(out_width), int(input.height)};
    vkCmdPushConstants(frame.cmd, filter_layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(params), params);
    vkCmdDispatch(frame.cmd, (out_width + 15) / 16, (input.height + 15) / 16, 1);
    const VkMemoryBarrier2 memory{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, .srcAccessMask = VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT};
    const VkDependencyInfo after{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &memory};
    vkCmdPipelineBarrier2(frame.cmd, &after);
    return image.view;
}

// The sRGB (srgb) or UNORM sibling of an 8-bit format, or UNDEFINED. sRGB display buffers are sampled through the UNORM view,
// so the scaling keeps the encoded bytes; CMAA2 reads the sRGB view, linear on fetch.
VkFormat Sibling(VkFormat f, bool srgb) {
    constexpr VkFormat pairs[][2]{{VK_FORMAT_R8G8B8A8_UNORM, VK_FORMAT_R8G8B8A8_SRGB}, {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_B8G8R8A8_SRGB},
                                  {VK_FORMAT_A8B8G8R8_UNORM_PACK32, VK_FORMAT_A8B8G8R8_SRGB_PACK32}};
    for (const auto& p : pairs)
        if (f == p[!srgb]) return p[srgb];
    return VK_FORMAT_UNDEFINED;
}

void DestroySwapchainViews() {
    for (auto view : views) vkDestroyImageView(device, view, nullptr);
    for (auto semaphore : rendered) vkDestroySemaphore(device, semaphore, nullptr);
    views.clear(); rendered.clear();
}

std::vector<VkSurfaceFormatKHR> SurfaceFormats() {
    const auto& vk = Vulkan::Get();
    std::vector<VkSurfaceFormatKHR> formats;
    VkResult result;
    do {
        u32 count{};
        Check(vkGetPhysicalDeviceSurfaceFormatsKHR(vk.physical, vk.surface, &count, nullptr), "Count surface formats");
        if (!count) throw std::runtime_error("The window surface has no formats");
        formats.resize(count);
        result = vkGetPhysicalDeviceSurfaceFormatsKHR(vk.physical, vk.surface, &count, formats.data());
        Check(result, "Query surface formats");
        formats.resize(count);
    } while (result == VK_INCOMPLETE);
    return formats;
}

VkSurfaceFormatKHR SdrFormat(std::span<const VkSurfaceFormatKHR> formats) {
    constexpr auto srgb = VK_COLOR_SPACE_SRGB_NONLINEAR_KHR;
    for (VkFormat packing : {VK_FORMAT_B8G8R8A8_UNORM, VK_FORMAT_R8G8B8A8_UNORM}) {
        const auto preferred = std::ranges::find_if(formats, [packing](const auto& f) {
            return f.format == packing && f.colorSpace == srgb;
        });
        if (preferred != formats.end()) return *preferred;
    }
    const auto sdr = std::ranges::find(formats, srgb, &VkSurfaceFormatKHR::colorSpace);
    if (sdr == formats.end()) throw std::runtime_error("The window surface has no SDR format");
    return sdr->format == VK_FORMAT_UNDEFINED ? VkSurfaceFormatKHR{VK_FORMAT_B8G8R8A8_UNORM, srgb} : *sdr;
}

ImGui_ImplVulkan_PipelineInfo DialogPipeline() {
    ImGui_ImplVulkan_PipelineInfo info{};
    info.PipelineRenderingCreateInfo = {.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO,
        .colorAttachmentCount = 1, .pColorAttachmentFormats = &format.format};
    return info;
}

void CreateOutputPipelines();

// False while the window has no area or its surface changes during creation. `why`: logged with each attempt (200 at most).
bool CreateSwapchain(std::string_view why) {
    const auto& vk = Vulkan::Get();
    VkSurfaceCapabilitiesKHR caps{};
    Check(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(vk.physical, vk.surface, &caps), "Query surface");
    const auto [width, height] = window_size.load(std::memory_order_relaxed);
    const bool variable = caps.currentExtent.width == UINT32_MAX;
    if (variable && (!width || !height)) return false;
    const VkExtent2D next_extent = !variable ? caps.currentExtent : VkExtent2D{
        std::clamp(width, caps.minImageExtent.width, caps.maxImageExtent.width),
        std::clamp(height, caps.minImageExtent.height, caps.maxImageExtent.height)};
    static u32 attempts = 0;
    const auto note = [&, n = ++attempts](const std::string& outcome) {
        if (n <= 200)
            Log(std::format("Presentation: swapchain #{} ({}): window {}x{}, surface {}x{}, flags {:#x}: {}", n, why, width, height,
                            caps.currentExtent.width, caps.currentExtent.height, u64(SDL_GetWindowFlags(window)), outcome));
    };
    if (!next_extent.width || !next_extent.height) return note("skipped, no area"), false;
    auto next_format = format;
    if (hdr) {
        const auto formats = SurfaceFormats();
        if (!display_allows_hdr.load(std::memory_order_relaxed) || std::ranges::none_of(formats, [](const auto& f) {
                return f.format == format.format && f.colorSpace == format.colorSpace;
            })) next_format = SdrFormat(formats);
    }
    {
        // The whole device idle, as vkDeviceWaitIdle did, but one queue at a time under its own lock (vkDeviceWaitIdle raced the
        // renderer's copy queues, which have their own locks): this queue, then the renderer's.
        std::scoped_lock lock(PresentMutex());
        Check(vkQueueWaitIdle(queue), "Idle queue before recreating the swapchain");
    }
    Check(VkResult(GpuThread::WaitRendererIdle()), "Idle renderer queues before recreating the swapchain");
    if (auto* t = timing.load(std::memory_order_acquire)) t->Detach();
    DestroySwapchainViews();
#ifdef _WIN32
    if (std::exchange(exclusive_held, false)) release_exclusive(device, swapchain);
    VkSurfaceFullScreenExclusiveWin32InfoEXT monitor{.sType = VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_WIN32_INFO_EXT,
        .hmonitor = exclusive_mode ? MonitorFromWindow(static_cast<HWND>(SDL_GetPointerProperty(SDL_GetWindowProperties(window),
                                         SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr)), MONITOR_DEFAULTTONEAREST) : nullptr};
    VkSurfaceFullScreenExclusiveInfoEXT exclusive{.sType = VK_STRUCTURE_TYPE_SURFACE_FULL_SCREEN_EXCLUSIVE_INFO_EXT,
        .pNext = exclusive_mode ? &monitor : nullptr,
        .fullScreenExclusive = exclusive_mode ? VK_FULL_SCREEN_EXCLUSIVE_APPLICATION_CONTROLLED_EXT : VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT};
    const void* chain = vk.full_screen_exclusive ? &exclusive : nullptr;
#else
    const void* chain = nullptr;
#endif
    const VkSwapchainLatencyCreateInfoNV latency{.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_LATENCY_CREATE_INFO_NV, .pNext = chain, .latencyModeEnable = VK_TRUE};
    swapchain_can_copy = (caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0;  // screenshots
    VkSwapchainCreateInfoKHR info{
        .sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR, .pNext = chain, .surface = vk.surface,
        .minImageCount = std::min(std::max(caps.minImageCount, 3u), caps.maxImageCount ? caps.maxImageCount : 3u),
        .imageFormat = next_format.format, .imageColorSpace = next_format.colorSpace, .imageExtent = next_extent, .imageArrayLayers = 1,
        .imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | (swapchain_can_copy ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0u),
        .imageSharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .preTransform = caps.currentTransform, .compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR,
        .presentMode = present_mode, .clipped = VK_TRUE, .oldSwapchain = swapchain};
    // VK_KHR_present_wait2 where the window's surface supports it, else VK_KHR_present_wait (Reflex markers take either's IDs).
    swapchain_wait2 = false;
#ifdef VK_KHR_present_wait2
    if (vk.present_wait2) {
        static const auto surface_caps = reinterpret_cast<PFN_vkGetPhysicalDeviceSurfaceCapabilities2KHR>(
            vkGetInstanceProcAddr(vk.instance, "vkGetPhysicalDeviceSurfaceCapabilities2KHR"));
        VkSurfaceCapabilitiesPresentWait2KHR wait2{.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_WAIT_2_KHR};
        VkSurfaceCapabilitiesPresentId2KHR id2{.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_PRESENT_ID_2_KHR, .pNext = &wait2};
        VkSurfaceCapabilities2KHR caps2{.sType = VK_STRUCTURE_TYPE_SURFACE_CAPABILITIES_2_KHR, .pNext = &id2};
        const VkPhysicalDeviceSurfaceInfo2KHR surface{.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SURFACE_INFO_2_KHR, .surface = vk.surface};
        swapchain_wait2 = surface_caps && surface_caps(vk.physical, &surface, &caps2) == VK_SUCCESS &&
                          id2.presentId2Supported && wait2.presentWait2Supported;
        if (swapchain_wait2) info.flags |= VK_SWAPCHAIN_CREATE_PRESENT_ID_2_BIT_KHR | VK_SWAPCHAIN_CREATE_PRESENT_WAIT_2_BIT_KHR;
    }
#endif
    if (vk.reflex && reflex_requested && (swapchain_wait2 || vk.present_wait)) info.pNext = &latency;
    VkSwapchainKHR created{};
    const auto attempt = [&] {
        const auto result = vkCreateSwapchainKHR(device, &info, nullptr, &created);
        // The driver retires oldSwapchain even if creation fails.
        if (result != VK_SUCCESS && swapchain) {
            vkDestroySwapchainKHR(device, std::exchange(swapchain, VkSwapchainKHR{}), nullptr);
            info.oldSwapchain = VK_NULL_HANDLE;
        }
        return result;
    };
    const auto create = [&] {
        const auto result = attempt();
#ifdef _WIN32
        if (exclusive_mode && result == VK_ERROR_INITIALIZATION_FAILED) {
            Log("Presentation: exclusive swapchain creation refused (-3), retrying with composed presentation");
            exclusive_mode = exclusive_lost = false;
            exclusive.pNext = nullptr;
            exclusive.fullScreenExclusive = VK_FULL_SCREEN_EXCLUSIVE_DISALLOWED_EXT;
            return attempt();
        }
#endif
        return result;
    };
    VkResult result = create();
    if (next_format.colorSpace == VK_COLOR_SPACE_HDR10_ST2084_EXT &&
        (result == VK_ERROR_INITIALIZATION_FAILED || result == VK_ERROR_FORMAT_NOT_SUPPORTED)) {
        next_format = SdrFormat(SurfaceFormats());
        info.imageFormat = next_format.format;
        info.imageColorSpace = next_format.colorSpace;
        result = create();
    }
    if (result == VK_ERROR_OUT_OF_DATE_KHR) return note("out of date during creation"), false;
    if (result < 0) note(std::format("failed ({})", int(result)));
    Check(result, "Create swapchain");
    if (swapchain) vkDestroySwapchainKHR(device, swapchain, nullptr);
    swapchain = created;
    extent = next_extent;
    swapchain_window_size = variable ? VkExtent2D{width, height} : VkExtent2D{};
    format = next_format;
    if (hdr && format.colorSpace != VK_COLOR_SPACE_HDR10_ST2084_EXT) {
        hdr.reset();
        vkDestroyPipeline(device, pipeline, nullptr);
        if (probe_pipeline) vkDestroyPipeline(device, probe_pipeline, nullptr);
        CreateOutputPipelines();
        ImGui::Core::UseSdrPipeline(DialogPipeline());
        Log("Presentation: HDR10 unavailable, switched to SDR");
    }
    u32 count{};
    vkGetSwapchainImagesKHR(device, swapchain, &count, nullptr);
    images.resize(count);
    vkGetSwapchainImagesKHR(device, swapchain, &count, images.data());
    for (auto image : images) {
        const VkImageViewCreateInfo view_info{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .image = image,
            .viewType = VK_IMAGE_VIEW_TYPE_2D, .format = format.format,
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        Check(vkCreateImageView(device, &view_info, nullptr, &views.emplace_back()), "Create swapchain view");
        const VkSemaphoreCreateInfo semaphore_info{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        Check(vkCreateSemaphore(device, &semaphore_info, nullptr, &rendered.emplace_back()), "Create semaphore");
    }
    present_id = 0;
    if (auto* t = timing.load(std::memory_order_acquire)) t->Attach(swapchain, swapchain_wait2);
    note(std::format("{}x{}, format {} space {}, mode {}, {} images", extent.width, extent.height, int(format.format), int(format.colorSpace),
                     int(present_mode), count));
    return true;
}

// Why a swapchain is remade, for its log line.
std::string RemakeReason(std::string_view where, VkResult result) {
    return std::format("{} {}", where, result == VK_SUBOPTIMAL_KHR ? "suboptimal" : result == VK_ERROR_OUT_OF_DATE_KHR ? "out of date"
                                     : result == VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT ? "lost exclusive full screen" : std::to_string(int(result)));
}

// The swapchain must be remade: out of date, or its exclusive access taken away (taken again as soon as the window has the focus;
// a retry delay here was pushed on by every failing frame, so it never came: black screen after Alt+Tab). Out of exclusive mode
// (refused) it is only remade, without exclusive access.
bool Remake(VkResult result) {
    if (result != VK_ERROR_FULL_SCREEN_EXCLUSIVE_MODE_LOST_EXT) return result == VK_ERROR_OUT_OF_DATE_KHR;
    if (exclusive_mode && !std::exchange(exclusive_lost, true)) Log("Presentation: exclusive full screen lost");
    exclusive_held = false;
    return true;
}

#ifdef _WIN32
// Exclusive mode: taken while the window is full screen with the input focus, given back when it loses either. Refused: exclusive
// mode ends, and the swapchain is remade without it when the driver next fails it (NVIDIA: on the next acquire).
void HoldExclusive() {
    const SDL_WindowFlags flags = SDL_GetWindowFlags(window);
    const bool want = (flags & SDL_WINDOW_INPUT_FOCUS) && (flags & SDL_WINDOW_FULLSCREEN) && !(flags & SDL_WINDOW_MINIMIZED);
    if (want == exclusive_held) return;
    if (!want) {
        const VkResult result = release_exclusive(device, swapchain);
        if (result == VK_ERROR_DEVICE_LOST) Check(result, "Release exclusive full screen");
        exclusive_held = false;
        exclusive_remade = false;
        Log("Presentation: exclusive full screen released");
        Redraw();
        return;
    }
    const VkResult result = acquire_exclusive(device, swapchain);
    if (result == VK_ERROR_DEVICE_LOST) Check(result, "Acquire exclusive full screen");
    if (Remake(result) && !exclusive_remade) {
        exclusive_remade = true;
        Log("Presentation: exclusive full screen swapchain out of date; recreating");
        if (CreateSwapchain("exclusive full screen out of date")) {
            exclusive_lost = false;
            Redraw();
        }
        return;
    }
    exclusive_remade = false;
    exclusive_mode = exclusive_held = result == VK_SUCCESS;
    exclusive_lost = false;  // frames again
    Log(exclusive_held ? "Presentation: exclusive full screen acquired"
                       : "Presentation: exclusive full screen refused (" + std::to_string(int(result)) + "); composed from now on");
    Redraw();
}
#endif

// The flipped display buffer: a view of its image the pass can sample (UNORM sibling of an sRGB format; a BGRA buffer in an
// RGBA image is read as BGRA, byte for byte) and the area of the swapchain it fills, letterboxed with its aspect kept.
// False if the renderer has not drawn it.
bool Show(Frame& frame, VkRect2D& area, VkExtent2D& input, u64 address, bool bgra) {
    Gpu::Surface game{};
    if (!GpuThread::DisplaySurface(address, game)) return false;
    input = {game.w, game.h};
    const bool swap = bgra && (game.format == VK_FORMAT_R8G8B8A8_SRGB || game.format == VK_FORMAT_R8G8B8A8_UNORM);
    const VkFormat unorm = Sibling(game.format, false);
    const VkFormat view_format = swap ? VK_FORMAT_B8G8R8A8_UNORM : unorm ? unorm : game.format;
    if (!frame.game || frame.game_image != game.image || frame.game_format != view_format) {
        for (VkImageView* old : {&frame.game, &frame.linear})
            if (*old) vkDestroyImageView(device, std::exchange(*old, VkImageView{}), nullptr);
        // Sampled only: the target can be a storage image, which an sRGB (or, on some GPUs, a BGRA) format cannot be.
        const VkImageViewUsageCreateInfo sampled{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_USAGE_CREATE_INFO, .usage = VK_IMAGE_USAGE_SAMPLED_BIT};
        VkImageViewCreateInfo view{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO, .pNext = &sampled, .image = game.image, .viewType = VK_IMAGE_VIEW_TYPE_2D,
            .format = view_format, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        Check(vkCreateImageView(device, &view, nullptr, &frame.game), "Create display buffer view");
        view.format = Sibling(view_format, true);  // no sibling (not 8-bit): no CMAA2
        if (anti_aliasing == AntiAliasing::Cmaa2 && view.format)
            Check(vkCreateImageView(device, &view, nullptr, &frame.linear), "Create display buffer sRGB view");
        frame.game_image = game.image;
        frame.game_format = view_format;
    }
    const float scale = std::min(float(extent.width) / float(game.w), float(extent.height) / float(game.h));
    const int w = std::max(1, int(float(game.w) * scale)), h = std::max(1, int(float(game.h) * scale));
    area = {{(int(extent.width) - w) / 2, (int(extent.height) - h) / 2}, {u32(w), u32(h)}};
    return true;
}

// A screen capture while nothing can be presented (no focus out of exclusive mode, minimized): the same pass, ImGui
// included, into an image of the window's last size, read back and never presented.
Scaled shot_target{};
VkExtent2D last_extent{};

VkRect2D CinematicPicture(VkRect2D area, VkExtent2D input) {
    const s64 width = s64(input.width) * 9, height = s64(input.height) * 16;
    if (std::abs(width - height) * 100 < height) return area;
    if (width > height) {
        const u32 picture = u32(std::min<u64>(area.extent.width, (u64(area.extent.height) * 16 + 4) / 9));
        area.offset.x += s32((area.extent.width - picture) / 2);
        area.extent.width = picture;
    } else {
        const u32 picture = u32(std::clamp<u64>((u64(area.extent.width) * 9 + 8) / 16, 1, area.extent.height));
        area.offset.y += s32((area.extent.height - picture) / 2);
        area.extent.height = picture;
    }
    return area;
}

void Draw(s64 latch, u64 address, bool bgra, u64 guest_frame, bool cinematic, std::function<void()> on_submitted) {
    CompleteGuard complete{std::move(on_submitted)};
    const bool want_screen = LiveFrame::Wanted(LiveFrame::kScreen);
    // Wayland can keep presenting the old buffers after a resize without reporting OUT_OF_DATE.
    const auto size = window_size.load(std::memory_order_relaxed);
    const bool resized = swapchain_window_size.width &&
        (size.width != swapchain_window_size.width || size.height != swapchain_window_size.height);
    bool offscreen = (SDL_GetWindowFlags(window) & SDL_WINDOW_MINIMIZED) != 0 ||
                     ((!swapchain || resized || (hdr && !display_allows_hdr.load(std::memory_order_relaxed))) &&
                      !CreateSwapchain(!swapchain ? "none yet" : resized ? "window resized" : "HDR display off"));
#ifdef _WIN32
    offscreen |= exclusive_lost;
#endif
    if (offscreen && !want_screen) return;
    if (extent.width && extent.height) last_extent = extent;
    if (offscreen && !last_extent.width) return LiveFrame::Screen(0, 0, 0, 0, nullptr);
    if (offscreen) extent = last_extent;
    const u32 slot = frame_index;
    auto& frame = frames[slot];
    frame_index ^= 1;
    const auto t_start = std::chrono::steady_clock::now();  // frame recorder: the fence and acquire waits, then the present
    Check(vkWaitForFences(device, 1, &frame.fence, VK_TRUE, UINT64_MAX), "Wait for presentation frame");
    if (frame.probed) {
        u64 samples{};
        const VkResult q = vkGetQueryPoolResults(device, probe_queries, slot, 1, sizeof(samples), &samples, sizeof(samples), VK_QUERY_RESULT_64_BIT);
        if (q == VK_SUCCESS && samples) Splash::NonBlackFrame();
        else if (q < 0) Check(q, "Query splash frame probe");
        frame.probed = false;
    }
    u32 index{};
    auto* t = timing.load(std::memory_order_acquire);
    const bool take_latest = !offscreen && !cinematic && latch && fifo_available && t->DisplaySlowerThanGuest();
    const auto acquire_start = std::chrono::steady_clock::now();
    if (!offscreen) {
        if (latch) t->AwaitDisplayed();
        const auto acquired = t->Acquire(frame.acquired, take_latest ? fifo_available : VK_NULL_HANDLE, &index);
        if (Remake(acquired)) {
            const bool remade = CreateSwapchain(RemakeReason("acquire", acquired));
            if (!want_screen) {
                if (remade && !exclusive_lost && remake_retries < 4) { ++remake_retries; Redraw(); }
                return;
            }
            offscreen = true, extent = last_extent;
        } else {
            Check(acquired, "Acquire swapchain image");
        }
    }
    if (offscreen) ResizeScaled(shot_target, extent, format.format, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT);
    const VkImage dst_image = offscreen ? shot_target.image : images[index];
    const VkImageView dst_view = offscreen ? shot_target.view : views[index];
    if (take_latest && !offscreen) {
        // Acquire can return before the image is usable. Wait here so the shared GPU queue stays free.
        Check(vkWaitForFences(device, 1, &fifo_available, VK_TRUE, UINT64_MAX), "Wait for FIFO image");
        Check(vkResetFences(device, 1, &fifo_available), "Reset FIFO image fence");
        std::vector<std::function<void()>> superseded;
        {
            std::scoped_lock lock(flip_mutex);
            if (!flip_queue.empty()) {
                if (complete.fn) superseded.push_back(std::exchange(complete.fn, {}));
                while (flip_queue.size() > 1) {
                    auto old = std::move(flip_queue.front());
                    flip_queue.pop_front();
                    if (old.on_submitted) superseded.push_back(std::move(old.on_submitted));
                }
                auto latest = std::move(flip_queue.front());
                flip_queue.pop_front();
                latch = latest.flip_time;
                address = display = latest.address;
                bgra = display_bgra = latest.bgra;
                cinematic = display_cinematic = latest.cinematic;
                display_work = latest.work;
                guest_frame = latest.frame_id;
                complete.fn = std::move(latest.on_submitted);
            }
        }
        for (auto& cb : superseded) cb();
    }
    const auto t_acquired = std::chrono::steady_clock::now();
    vkResetFences(device, 1, &frame.fence);
    vkResetCommandBuffer(frame.cmd, 0);
    const VkCommandBufferBeginInfo begin{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
                                         .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkBeginCommandBuffer(frame.cmd, &begin);
    VkRect2D area{};
    VkExtent2D input{};
    const bool shown = Show(frame, area, input, address, bgra);
    {
        static u32 prev_sw{}, prev_sh{}, prev_aw{}, prev_ah{};
        static s32 prev_ax{}, prev_ay{};
        const s32 ax = shown ? area.offset.x : 0, ay = shown ? area.offset.y : 0;
        const u32 aw = shown ? area.extent.width : extent.width, ah = shown ? area.extent.height : extent.height;
        if (extent.width != prev_sw || extent.height != prev_sh || ax != prev_ax || ay != prev_ay || aw != prev_aw || ah != prev_ah) {
            prev_sw = extent.width, prev_sh = extent.height, prev_ax = ax, prev_ay = ay, prev_aw = aw, prev_ah = ah;
            LiveFrame::Geometry(extent.width, extent.height, ax, ay, aw, ah);
        }
    }
    const bool probe = shown && probe_pipeline && Splash::NeedsFrameProbe();
    if (probe) vkCmdResetQueryPool(frame.cmd, probe_queries, slot, 1);
    // One barrier: the swapchain image (acquired at the color output stage) to a render target, the renderer's earlier
    // writes to the display buffer on a shared queue visible to the pass, and the previous use of this frame's
    // presentation filter state (storage) ordered before this one.
    constexpr VkPipelineStageFlags2 written = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT |
                                              VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_TRANSFER_BIT;
    const VkMemoryBarrier2 memory{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, .srcStageMask = written,
        .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        .dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT};
    const VkImageMemoryBarrier2 target{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, .dstStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
        .dstAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT,
        .oldLayout = VK_IMAGE_LAYOUT_UNDEFINED, .newLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .image = dst_image,
        .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
    const VkDependencyInfo before{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = shown, .pMemoryBarriers = &memory,
                                  .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &target};
    vkCmdPipelineBarrier2(frame.cmd, &before);
    VkImageView source = frame.game;
    if (shown && frame.linear) source = ApplyCmaa(frame, input);
    else if (shown && faaa_pipeline) source = ApplyFaaa(frame, input);
    if (shown && scaling == ScalingFilter::Fsr1 && area.extent.width >= input.width && area.extent.height >= input.height &&
        (area.extent.width > input.width || area.extent.height > input.height)) {
        source = Upscale(frame, source, input, area.extent);
    } else if (shown && scaling == ScalingFilter::Fsr1 && area.extent.width < input.width) {
        source = DownscaleX(frame, source, input, area.extent.width);
    } else if (!frame.scaled.empty()) {
        for (auto& s : frame.scaled) FreeScaled(s);
        frame.scaled.clear();
    }
    // The bars are cleared; a buffer that fills the window overwrites every pixel.
    const VkRect2D picture = shown && cinematic ? CinematicPicture(area, input) : area;
    const bool covers = shown && picture.extent.width == extent.width && picture.extent.height == extent.height;
    const VkRenderingAttachmentInfo color{.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO, .imageView = dst_view,
        .imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .loadOp = covers ? VK_ATTACHMENT_LOAD_OP_DONT_CARE : VK_ATTACHMENT_LOAD_OP_CLEAR,
        .storeOp = VK_ATTACHMENT_STORE_OP_STORE, .clearValue = {.color = {{0, 0, 0, 1}}}};
    const VkRenderingInfo rendering{.sType = VK_STRUCTURE_TYPE_RENDERING_INFO, .renderArea = {{0, 0}, extent},
                                    .layerCount = 1, .colorAttachmentCount = 1, .pColorAttachments = &color};
    vkCmdBeginRendering(frame.cmd, &rendering);
    if (shown) {
        const VkViewport viewport{float(area.offset.x), float(area.offset.y), float(area.extent.width), float(area.extent.height), 0.f, 1.f};
        const VkDescriptorImageInfo image{sampler, source, VK_IMAGE_LAYOUT_GENERAL};
        const VkWriteDescriptorSet write{.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, .dstBinding = 0, .descriptorCount = 1,
                                         .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, .pImageInfo = &image};
        vkCmdBindPipeline(frame.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline);
        push_descriptor(frame.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_layout, 0, 1, &write);
        const float exponent = output_gamma.load(std::memory_order_relaxed);
        vkCmdPushConstants(frame.cmd, pipeline_layout, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(exponent), &exponent);
        vkCmdSetViewport(frame.cmd, 0, 1, &viewport);
        vkCmdSetScissor(frame.cmd, 0, 1, &picture);
        vkCmdDraw(frame.cmd, 3, 1, 0, 0);
        if (probe) {
            vkCmdBindPipeline(frame.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, probe_pipeline);
            vkCmdBeginQuery(frame.cmd, probe_queries, slot, 0);
            vkCmdDraw(frame.cmd, 3, 1, 0, 0);
            vkCmdEndQuery(frame.cmd, probe_queries, slot);
            frame.probed = true;
        }
    }
    {
        std::scoped_lock lock(PresentMutex());  // dialog font uploads use the queue
        ImGui::Core::Render(frame.cmd, queue);
    }
    vkCmdEndRendering(frame.cmd);
    // Order future renderer writes after our reads. On separate queues the
    // submission timeline carries this dependency across the queue boundary.
    const VkMemoryBarrier2 release_game{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
        .srcStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT,
        .dstStageMask = VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT};
    const bool cap_screen = LiveFrame::Wanted(LiveFrame::kScreen) || Screenshot::wanted.load(std::memory_order_relaxed);
    const auto capture_screen = [&](u32 texel) {
        LiveFrame::Screen(extent.width, extent.height, u32(format.format), texel, screen_stage.ptr, hdr ? &*hdr : nullptr);
        Screenshot::Take(extent, format.format, texel == 4 ? screen_stage.ptr : nullptr, hdr ? &*hdr : nullptr);
    };
    bool do_screen_copy = false;
    u32 screen_texel = 4;
    if (cap_screen) {
        screen_texel = format.format == VK_FORMAT_R16G16B16A16_SFLOAT ? 8u : 4u;
        if ((offscreen || swapchain_can_copy) && EnsureScreenStage(VkDeviceSize(extent.width) * extent.height * screen_texel)) {
            do_screen_copy = true;
            const VkImageMemoryBarrier2 to_src{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, .dstAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
                .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
                .image = dst_image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            const VkDependencyInfo dep_src{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = shown ? 1u : 0u,
                .pMemoryBarriers = &release_game, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_src};
            vkCmdPipelineBarrier2(frame.cmd, &dep_src);
            const VkBufferImageCopy region{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {0, 0, 0}, {extent.width, extent.height, 1}};
            vkCmdCopyImageToBuffer(frame.cmd, dst_image, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, screen_stage.buf, 1, &region);
            const VkMemoryBarrier2 to_host{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_WRITE_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_HOST_BIT, .dstAccessMask = VK_ACCESS_2_HOST_READ_BIT};
            const VkDependencyInfo dep_host{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &to_host};
            vkCmdPipelineBarrier2(frame.cmd, &dep_host);
            const VkImageMemoryBarrier2 to_present{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
                .srcStageMask = VK_PIPELINE_STAGE_2_TRANSFER_BIT, .srcAccessMask = VK_ACCESS_2_TRANSFER_READ_BIT,
                .dstStageMask = VK_PIPELINE_STAGE_2_NONE, .dstAccessMask = VK_ACCESS_2_NONE,
                .oldLayout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
                .image = dst_image, .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
            const VkDependencyInfo dep_present{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &to_present};
            if (!offscreen) vkCmdPipelineBarrier2(frame.cmd, &dep_present);
        } else {
            LiveFrame::Screen(0, 0, 0, 0, nullptr);
            Screenshot::Take(extent, format.format, nullptr, nullptr);
        }
    }
    if (!do_screen_copy && !offscreen) {
        const VkImageMemoryBarrier2 present_barrier{.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2,
            .srcStageMask = VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, .srcAccessMask = VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
            .oldLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, .newLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, .image = images[index],
            .subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
        const VkDependencyInfo after{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = shown ? 1u : 0u,
            .pMemoryBarriers = &release_game, .imageMemoryBarrierCount = 1, .pImageMemoryBarriers = &present_barrier};
        vkCmdPipelineBarrier2(frame.cmd, &after);
    } else if (!do_screen_copy && offscreen && shown) {
        const VkDependencyInfo release_dep{.sType = VK_STRUCTURE_TYPE_DEPENDENCY_INFO, .memoryBarrierCount = 1, .pMemoryBarriers = &release_game};
        vkCmdPipelineBarrier2(frame.cmd, &release_dep);
    }
    vkEndCommandBuffer(frame.cmd);
    const VkPipelineStageFlags wait_stage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    const VkSubmitInfo submit{.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO, .waitSemaphoreCount = offscreen ? 0u : 1u,
        .pWaitSemaphores = &frame.acquired, .pWaitDstStageMask = &wait_stage, .commandBufferCount = 1,
        .pCommandBuffers = &frame.cmd, .signalSemaphoreCount = offscreen ? 0u : 1u, .pSignalSemaphores = offscreen ? nullptr : &rendered[index]};
    {
        std::scoped_lock lock(Vulkan::QueueMutex());
        Check(presentation ? presentation->Submit(queue, submit, frame.fence, display_work) : vkQueueSubmit(queue, 1, &submit, frame.fence),
              "Submit presentation frame");
    }
    complete.Fire();
    if (offscreen) {
        Check(vkWaitForFences(device, 1, &frame.fence, VK_TRUE, UINT64_MAX), "Wait for screen capture");
        if (do_screen_copy) capture_screen(screen_texel);
        return;
    }
    const u64 id = t->ReflexActive() ? (guest_frame > present_id ? guest_frame : 0) : present_id + 1;
    if (id) present_id = id;
    const VkPresentIdKHR identity{.sType = VK_STRUCTURE_TYPE_PRESENT_ID_KHR, .swapchainCount = 1, .pPresentIds = &id};
    const void* ids = Vulkan::Get().present_wait ? &identity : nullptr;
#ifdef VK_KHR_present_wait2
    const VkPresentId2KHR identity2{.sType = VK_STRUCTURE_TYPE_PRESENT_ID_2_KHR, .swapchainCount = 1, .pPresentIds = &id};
    if (swapchain_wait2) ids = &identity2;
#endif
    const VkPresentInfoKHR present{.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR, .pNext = ids, .waitSemaphoreCount = 1,
        .pWaitSemaphores = &rendered[index], .swapchainCount = 1, .pSwapchains = &swapchain, .pImageIndices = &index};
    const auto acquire_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(t_acquired - acquire_start).count();
    const bool reserve = present_mode == VK_PRESENT_MODE_FIFO_KHR && !cinematic && GpuThread::SustainedReserve();
    const VkResult presented = t->PaceAndPresent(queue, frame.fence, present, id, latch, acquire_ns,
        std::chrono::duration_cast<std::chrono::nanoseconds>(t_acquired.time_since_epoch()).count(), reserve, PresentMutex());
    LatencyProbe::Trace('A', acquire_ns);
    LatencyProbe::Presented(address, t->ReflexActive(), t->Locked());
    if (do_screen_copy && screen_stage.ptr) {
        Check(vkWaitForFences(device, 1, &frame.fence, VK_TRUE, UINT64_MAX), "Wait for screen capture");
        capture_screen(screen_texel);
    }
    GpuThread::RecordPresent(t_start, t_acquired);
    if (presented == VK_SUBOPTIMAL_KHR || Remake(presented)) {
        if (CreateSwapchain(RemakeReason("present", presented)) && !exclusive_lost && remake_retries < 4) { ++remake_retries; Redraw(); }
    } else {
        Check(presented, "Present");
        remake_retries = 0;
    }
}

VkPipeline CreateCompute(std::span<const u32> code, VkPipelineLayout layout) {
    const VkShaderModuleCreateInfo module_info{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO,
        .codeSize = code.size_bytes(), .pCode = code.data()};
    VkShaderModule module{};
    Check(vkCreateShaderModule(device, &module_info, nullptr, &module), "Create post-effect shader");
    const VkPipelineShaderStageCreateInfo stage{.sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO,
        .stage = VK_SHADER_STAGE_COMPUTE_BIT, .module = module, .pName = "main"};
    const VkComputePipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO, .stage = stage, .layout = layout};
    VkPipeline result{};
    const VkResult status = vkCreateComputePipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &result);
    vkDestroyShaderModule(device, module, nullptr);
    Check(status, "Create post-effect pipeline");
    return result;
}

void CreatePassResources(const Config& config) {
    static constexpr const char* lanczos_h_compute = R"(#version 450
layout(local_size_x = 16, local_size_y = 16) in;
layout(set = 0, binding = 0) uniform sampler2D src_tex;
layout(set = 0, binding = 1, rgba16f) writeonly uniform image2D dst_img;
layout(push_constant) uniform Params { int in_w; int out_w; int height; };
float weight(float x) {
    x = abs(x);
    if (x < 0.00001) return 1.0;
    if (x >= 2.0) return 0.0;
    float p = 3.141592653589793 * x;
    return sin(p) * sin(p * 0.5) / (p * p * 0.5);
}
void main() {
    ivec2 p = ivec2(gl_GlobalInvocationID.xy);
    if (p.x >= out_w || p.y >= height) return;
    float ratio = float(in_w) / float(out_w);
    float pos = (float(p.x) + 0.5) * ratio - 0.5;
    int center = int(floor(pos));
    int radius = int(ceil(2.0 * ratio));
    vec4 sum = vec4(0.0);
    float total = 0.0;
    for (int x = -radius; x <= radius; ++x) {
        float w = weight((float(center + x) - pos) / ratio);
        sum += texelFetch(src_tex, ivec2(clamp(center + x, 0, in_w - 1), p.y), 0) * w;
        total += w;
    }
    imageStore(dst_img, p, sum / total);
})";
    const VkFilter filter = VK_FILTER_LINEAR;
    const VkSamplerCreateInfo sampler_info{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO, .magFilter = filter, .minFilter = filter,
        .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE, .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
        .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE};
    Check(vkCreateSampler(device, &sampler_info, nullptr, &sampler), "Create presentation sampler");
    const VkDescriptorSetLayoutBinding binding{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT, nullptr};
    const VkDescriptorSetLayoutCreateInfo set_info{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
        .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = 1, .pBindings = &binding};
    Check(vkCreateDescriptorSetLayout(device, &set_info, nullptr, &set_layout), "Create presentation descriptor layout");
    // VideoOut gamma on the encoded output values: out = in ^ gamma (the PS4 curve is not documented; 0.8 brightens, as the game expects).
    const VkPushConstantRange output_constants{VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof(float)};
    const VkPipelineLayoutCreateInfo layout_info{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &set_layout,
        .pushConstantRangeCount = 1, .pPushConstantRanges = &output_constants};
    Check(vkCreatePipelineLayout(device, &layout_info, nullptr, &pipeline_layout), "Create presentation pipeline layout");
    push_descriptor = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(vkGetDeviceProcAddr(device, "vkCmdPushDescriptorSetKHR"));
    if (!push_descriptor) throw std::runtime_error("vkCmdPushDescriptorSetKHR is missing");
    const bool faaa = config.anti_aliasing == AntiAliasing::Faaa || config.anti_aliasing == AntiAliasing::SmaaFaaa;
    if (config.scaling_filter == ScalingFilter::Fsr1 || faaa) {
        const VkDescriptorSetLayoutBinding bindings[2]{
            {0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
            {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
        const VkDescriptorSetLayoutCreateInfo set{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = 2, .pBindings = bindings};
        Check(vkCreateDescriptorSetLayout(device, &set, nullptr, &filter_set), "Create presentation filter descriptor layout");
        const VkPushConstantRange constants{VK_SHADER_STAGE_COMPUTE_BIT, 0, 64};
        VkPipelineLayoutCreateInfo layout{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
            .setLayoutCount = 1, .pSetLayouts = &filter_set};
        if (config.scaling_filter == ScalingFilter::Fsr1) layout.pushConstantRangeCount = 1, layout.pPushConstantRanges = &constants;
        Check(vkCreatePipelineLayout(device, &layout, nullptr, &filter_layout), "Create presentation filter pipeline layout");
    }
    if (faaa) faaa_pipeline = CreateCompute(faaa_spv, filter_layout);
    if (config.scaling_filter == ScalingFilter::Fsr1) {
        easu_pipeline = CreateCompute(easu_spv, filter_layout);
        Gcn::Compiler compiler;
        std::string error;
        const auto lh_spirv = compiler.Spirv(lanczos_h_compute, shaderc_compute_shader, error);
        if (lh_spirv.empty()) throw std::runtime_error("Presentation Lanczos-H shader: " + error);
        lanczos_h_pipeline = CreateCompute(lh_spirv, filter_layout);
    }
    if (config.anti_aliasing == AntiAliasing::Cmaa2) {
        std::array<VkDescriptorSetLayoutBinding, 9> bindings{};
        for (u32 i = 0; i < bindings.size(); ++i) bindings[i] = {i, CmaaType(i), 1, VK_SHADER_STAGE_COMPUTE_BIT};
        const VkDescriptorSetLayoutCreateInfo set{.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO,
            .flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, .bindingCount = u32(bindings.size()), .pBindings = bindings.data()};
        Check(vkCreateDescriptorSetLayout(device, &set, nullptr, &cmaa_set), "Create CMAA2 descriptor layout");
        const VkPipelineLayoutCreateInfo layout{.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, .setLayoutCount = 1, .pSetLayouts = &cmaa_set};
        Check(vkCreatePipelineLayout(device, &layout, nullptr, &cmaa_layout), "Create CMAA2 pipeline layout");
        const std::span<const u32> code[]{cmaa0_spv, cmaa1_spv, cmaa2_spv, cmaa3_spv};
        for (size_t pass = 0; pass < cmaa_pipelines.size(); ++pass) cmaa_pipelines[pass] = CreateCompute(code[pass], cmaa_layout);
    }
    if (!config.skip_intro) {
        const VkQueryPoolCreateInfo query_info{.sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, .queryType = VK_QUERY_TYPE_OCCLUSION, .queryCount = u32(frames.size())};
        Check(vkCreateQueryPool(device, &query_info, nullptr, &probe_queries), "Create splash frame queries");
    }
}

// The pass: a full-screen triangle (no vertex buffers) and one texture read, built for the current swapchain format.
void CreateOutputPipelines() {
    static constexpr const char* vertex = R"(#version 450
layout(location = 0) out vec2 uv;
void main() {
    uv = vec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(uv * 2.0 - 1.0, 0.0, 1.0);
})";
    static constexpr const char* lanczos = R"(
float weight(float x) {
    x = abs(x);
    if (x < 0.00001) return 1.0;
    if (x >= 2.0) return 0.0;
    float p = 3.141592653589793 * x;
    return sin(p) * sin(p * 0.5) / (p * p * 0.5);
}
vec4 filtered(vec2 uv) {
    ivec2 size = textureSize(game, 0);
    float ratio = max(fwidth(uv.y) * float(size.y), 1.0);
    if (ratio <= 1.0001) return texture(game, uv);
    float pos = uv.y * float(size.y) - 0.5;
    int center = int(floor(pos));
    int radius = int(ceil(2.0 * ratio));
    vec4 sum = vec4(0.0);
    float total = 0.0;
    for (int y = -radius; y <= radius; ++y) {
        float w = weight((float(center + y) - pos) / ratio);
        float vy = (float(clamp(center + y, 0, size.y - 1)) + 0.5) / float(size.y);
        sum += texture(game, vec2(uv.x, vy)) * w;
        total += w;
    }
    return sum / total;
})";
    const std::string fragment = std::string(R"(#version 450
layout(set = 0, binding = 0) uniform sampler2D game;
layout(push_constant) uniform Output { float gamma; };
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;)") + (scaling == ScalingFilter::Fsr1 ? lanczos : "\nvec4 filtered(vec2 uv) { return texture(game, uv); }") + (hdr ? Hdr::GameShader(*hdr) : R"(
void main() { color = vec4(pow(max(filtered(uv).rgb, 0.0), vec3(gamma)), 1.0); }
)");
    Gcn::Compiler compiler;
    std::string error;
    VkShaderModule modules[2]{};
    const char* sources[2]{vertex, fragment.c_str()};
    for (int k = 0; k < 2; ++k) {
        const auto spirv = compiler.Spirv(sources[k], k ? shaderc_fragment_shader : shaderc_vertex_shader, error);
        if (spirv.empty()) throw std::runtime_error("Presentation shader: " + error);
        const VkShaderModuleCreateInfo info{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spirv.size() * 4, .pCode = spirv.data()};
        Check(vkCreateShaderModule(device, &info, nullptr, &modules[k]), "Create presentation shader");
    }
    const VkPipelineShaderStageCreateInfo stages[2]{
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_VERTEX_BIT, modules[0], "main", nullptr},
        {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_FRAGMENT_BIT, modules[1], "main", nullptr}};
    const VkPipelineVertexInputStateCreateInfo vertex_input{.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
    const VkPipelineInputAssemblyStateCreateInfo assembly{.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO,
                                                          .topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST};
    const VkPipelineViewportStateCreateInfo viewport{.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO, .viewportCount = 1, .scissorCount = 1};
    const VkPipelineRasterizationStateCreateInfo raster{.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO,
                                                        .cullMode = VK_CULL_MODE_NONE, .lineWidth = 1.f};
    const VkPipelineMultisampleStateCreateInfo multisample{.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO,
                                                           .rasterizationSamples = VK_SAMPLE_COUNT_1_BIT};
    const VkPipelineColorBlendAttachmentState attachment{.colorWriteMask = 0xF};
    const VkPipelineColorBlendStateCreateInfo blend{.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO, .attachmentCount = 1, .pAttachments = &attachment};
    const VkDynamicState dynamic_states[]{VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
    const VkPipelineDynamicStateCreateInfo dynamic{.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO, .dynamicStateCount = 2, .pDynamicStates = dynamic_states};
    const VkPipelineRenderingCreateInfo rendering{.sType = VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO, .colorAttachmentCount = 1, .pColorAttachmentFormats = &format.format};
    const VkGraphicsPipelineCreateInfo info{.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO, .pNext = &rendering, .stageCount = 2, .pStages = stages,
        .pVertexInputState = &vertex_input, .pInputAssemblyState = &assembly, .pViewportState = &viewport, .pRasterizationState = &raster,
        .pMultisampleState = &multisample, .pColorBlendState = &blend, .pDynamicState = &dynamic, .layout = pipeline_layout};
    Check(vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &info, nullptr, &pipeline), "Create presentation pipeline");
    if (probe_queries) {
        // The probe writes its attachment, blended to what is there (source x 0 + destination x 1): a fragment shader that
        // writes nothing, with no depth attachment, may not run at all (Intel's Windows driver), and none of its fragments
        // is discarded or counted.
        const std::string probe_fragment = R"(#version 450
layout(set = 0, binding = 0) uniform sampler2D game;
layout(location = 0) in vec2 uv;
layout(location = 0) out vec4 color;
void main() {
    if (all(equal(texture(game, uv).rgb, vec3(0.0)))) discard;
    color = vec4(0.0);
}
)";
        const auto spirv = compiler.Spirv(probe_fragment, shaderc_fragment_shader, error);
        if (spirv.empty()) throw std::runtime_error("Splash frame probe shader: " + error);
        const VkShaderModuleCreateInfo module_info{.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, .codeSize = spirv.size() * 4, .pCode = spirv.data()};
        VkShaderModule fragment_module{};
        Check(vkCreateShaderModule(device, &module_info, nullptr, &fragment_module), "Create splash frame probe shader");
        VkPipelineShaderStageCreateInfo probe_stages[]{stages[0], stages[1]};
        probe_stages[1].module = fragment_module;
        const VkPipelineColorBlendAttachmentState unchanged{.blendEnable = VK_TRUE, .srcColorBlendFactor = VK_BLEND_FACTOR_ZERO,
            .dstColorBlendFactor = VK_BLEND_FACTOR_ONE, .colorBlendOp = VK_BLEND_OP_ADD, .srcAlphaBlendFactor = VK_BLEND_FACTOR_ZERO,
            .dstAlphaBlendFactor = VK_BLEND_FACTOR_ONE, .alphaBlendOp = VK_BLEND_OP_ADD, .colorWriteMask = 0xF};
        VkPipelineColorBlendStateCreateInfo probe_blend = blend;
        probe_blend.pAttachments = &unchanged;
        VkGraphicsPipelineCreateInfo probe_info = info;
        probe_info.pStages = probe_stages;
        probe_info.pColorBlendState = &probe_blend;
        const VkResult result = vkCreateGraphicsPipelines(device, VK_NULL_HANDLE, 1, &probe_info, nullptr, &probe_pipeline);
        vkDestroyShaderModule(device, fragment_module, nullptr);
        Check(result, "Create splash frame probe pipeline");
    }
    for (auto module : modules) vkDestroyShaderModule(device, module, nullptr);
}

void Run(const std::stop_token& token) {
    Common::SetCurrentThreadName("GOW3 presentation");
    struct ExitGuard {
        ~ExitGuard() {
            std::vector<std::function<void()>> leftover;
            {
                std::scoped_lock lock(flip_mutex);
                presenter_running = false;
                for (auto& f : flip_queue)
                    if (f.on_submitted) leftover.push_back(std::move(f.on_submitted));
                flip_queue.clear();
            }
            for (auto& cb : leftover) cb();
        }
    } exit_guard;
    Splash::Priority priority;  // the splash's frames keep up with the shader build
    // A redraw between two flips is one frame too many for the display: the pacing slows the game to drain it, over and over.
    bool flipping = false;
    while (!token.stop_requested()) {
        priority.Update();
        try {
#ifdef _WIN32
            if (exclusive_mode && swapchain) HoldExclusive();  // also while no frames come (16 ms wakes)
#endif
            s64 latch{};
            u64 address{};
            bool bgra{}, cinematic{};
            u64 guest_frame{};
            CompleteGuard complete;
            {
                std::unique_lock lock(flip_mutex);
                flip_cv.wait_for(lock, token, flipping ? flip_wait : kRedrawWait, [] { return !flip_queue.empty() || redraw || LiveFrame::Wanted(LiveFrame::kScreen); });
                if (token.stop_requested()) return;
                if (!flip_queue.empty()) {
                    flipping = true;
                    auto cur = std::move(flip_queue.front());
                    flip_queue.pop_front();
                    redraw = false;
                    remake_retries = 0;
                    latch = cur.flip_time;
                    guest_frame = cur.frame_id;
                    address = display = cur.address;
                    bgra = display_bgra = cur.bgra;
                    cinematic = display_cinematic = cur.cinematic;
                    display_work = cur.work;
                    complete.fn = std::move(cur.on_submitted);
                } else {
                    const bool was_redraw = std::exchange(redraw, false);
                    if (!was_redraw) flipping = false;
                    if (!was_redraw && !ImGui::Core::MustKeepDrawing() && !LiveFrame::Wanted(LiveFrame::kScreen)) continue;
                    address = display; bgra = display_bgra; cinematic = display_cinematic;
                }
            }
            Draw(latch, address, bgra, guest_frame, cinematic, std::exchange(complete.fn, {}));
        } catch (const std::exception& error) {
            Window::CloseOnPresentationError(error.what());
            return;
        }
    }
}
} // namespace

s64 TakeVblankCorrection() {
    auto* t = timing.load(std::memory_order_acquire);
    return t ? t->TakeCorrection() : 0;
}

bool VblankLocked() {
    auto* t = timing.load(std::memory_order_acquire);
    return t && t->Locked();
}

void UpdateDisplay() {
    display_allows_hdr.store(Hdr::DisplayAllowsHdr(window), std::memory_order_relaxed);
    if (auto* t = timing.load(std::memory_order_acquire)) t->UpdateDisplay(window);
}

std::pair<u32, u32> WindowSize() {
    const auto [width, height] = window_size.load(std::memory_order_relaxed);
    return {width, height};
}

void SetWindowSize(int width, int height) {
    window_size.store({u32(width), u32(height)}, std::memory_order_relaxed);
}

void Redraw() {
    { std::scoped_lock lock(flip_mutex); redraw = true; }
    flip_cv.notify_one();
}

void Flipped(u64 address, bool bgra, u64 frame_id, bool cinematic, u64 work, std::function<void()> on_submitted) {
    auto* const t = timing.load(std::memory_order_acquire);
    const bool take_latest = !cinematic && fifo_available && t && t->DisplaySlowerThanGuest();
    const s64 now = PresentationTiming::Now();
    LatencyProbe::Flipped(address);
    std::vector<std::function<void()>> complete_now;
    bool notify = false;
    {
        std::scoped_lock lock(flip_mutex);
        if (!presenter_running) {
            if (on_submitted) complete_now.push_back(std::move(on_submitted));
        } else if (take_latest) {
            for (auto& f : flip_queue)
                if (f.on_submitted) complete_now.push_back(std::move(f.on_submitted));
            flip_queue.clear();
            if (on_submitted) complete_now.push_back(std::move(on_submitted));
            flip_queue.push_back({address, bgra, frame_id, cinematic, work, now, {}});
            notify = true;
        } else {
            while (flip_queue.size() >= 2) {
                auto dropped = std::move(flip_queue.front());
                flip_queue.pop_front();
                display = dropped.address;
                display_bgra = dropped.bgra;
                display_cinematic = dropped.cinematic;
                display_work = dropped.work;
                if (dropped.on_submitted) complete_now.push_back(std::move(dropped.on_submitted));
            }
            flip_queue.push_back({address, bgra, frame_id, cinematic, work, now, std::move(on_submitted)});
            notify = true;
        }
    }
    if (notify) flip_cv.notify_one();
    for (auto& cb : complete_now) cb();
}

void SetGamma(float value) { output_gamma.store(value, std::memory_order_relaxed); }

void BeforeInput() { if (auto* t = timing.load(std::memory_order_acquire)) t->BeginInput(GpuThread::QueueLimited()); }
u64 EndSimulation() { if (auto* t = timing.load(std::memory_order_acquire)) return t->EndSimulation(); return 0; }
void BeginRender(u64 id) {
    render_frame = id;
    if (auto* t = timing.load(std::memory_order_acquire)) t->Marker(id, VK_LATENCY_MARKER_RENDERSUBMIT_START_NV);
}
void EndRender(u64 id) {
    rendered_frame.store(id, std::memory_order_release);
    if (auto* t = timing.load(std::memory_order_acquire)) t->Marker(id, VK_LATENCY_MARKER_RENDERSUBMIT_END_NV);
}
u64 FrameForFlip() { return render_frame ? render_frame : rendered_frame.load(std::memory_order_acquire); }

void Initialize(SDL_Window* sdl_window, const Config& config) {
    window = sdl_window;
    scaling = config.scaling_filter;
    flip_wait = std::max(kRedrawWait, std::chrono::nanoseconds(3 * FramePeriodNs(config.fps)));
    anti_aliasing = config.anti_aliasing;
    const auto& vk = Vulkan::Get();
    device = vk.device;
    presentation = vk.presentation && vk.presentation->queue ? vk.presentation : nullptr;
    queue = presentation ? presentation->queue : vk.queue;
    reflex_requested = config.nvidia_reflex;
    if (reflex_requested && !vk.reflex) Log("NVIDIA Reflex unavailable; using normal presentation pacing");
    const auto formats = SurfaceFormats();
    hdr = Hdr::Select(window, config, formats);
    display_allows_hdr.store(hdr.has_value(), std::memory_order_relaxed);
    format = hdr ? hdr->format : SdrFormat(formats);
    const VkPresentModeKHR wanted = config.vsync == VSync::Mailbox ? VK_PRESENT_MODE_MAILBOX_KHR
                                  : config.vsync == VSync::Off ? VK_PRESENT_MODE_IMMEDIATE_KHR : VK_PRESENT_MODE_FIFO_KHR;
    u32 mode_count{};
    vkGetPhysicalDeviceSurfacePresentModesKHR(vk.physical, vk.surface, &mode_count, nullptr);
    std::vector<VkPresentModeKHR> modes(mode_count);
    vkGetPhysicalDeviceSurfacePresentModesKHR(vk.physical, vk.surface, &mode_count, modes.data());
    if (std::ranges::find(modes, wanted) != modes.end()) present_mode = wanted;
    timing.store(new PresentationTiming(device, window, FramePeriodNs(config.fps), vk.present_wait, vk.present_wait2,
                                        vk.reflex && reflex_requested, config.vrr, present_mode != VK_PRESENT_MODE_IMMEDIATE_KHR),
                 std::memory_order_release);
#ifdef _WIN32
    // Mailbox presents composed: exclusive full screen with it was refused (-3), which left the screen black.
    const bool full_screen = vk.full_screen_exclusive && config.display_mode != DisplayMode::Windowed;
    exclusive_mode = full_screen && present_mode != VK_PRESENT_MODE_MAILBOX_KHR;
    if (exclusive_mode) {
        acquire_exclusive = reinterpret_cast<PFN_vkAcquireFullScreenExclusiveModeEXT>(vkGetDeviceProcAddr(device, "vkAcquireFullScreenExclusiveModeEXT"));
        release_exclusive = reinterpret_cast<PFN_vkReleaseFullScreenExclusiveModeEXT>(vkGetDeviceProcAddr(device, "vkReleaseFullScreenExclusiveModeEXT"));
        exclusive_mode = acquire_exclusive && release_exclusive;
    }
    if (full_screen && present_mode == VK_PRESENT_MODE_MAILBOX_KHR) Log("Presentation: Mailbox presents composed, without exclusive full screen");
#endif
    if (present_mode == VK_PRESENT_MODE_FIFO_KHR) {
        const VkFenceCreateInfo fence{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
        Check(vkCreateFence(device, &fence, nullptr, &fifo_available), "Create FIFO image fence");
    }

    const VkCommandPoolCreateInfo pool_info{.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO,
        .flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, .queueFamilyIndex = vk.family};
    Check(vkCreateCommandPool(device, &pool_info, nullptr, &pool), "Create command pool");
    for (auto& frame : frames) {
        const VkCommandBufferAllocateInfo allocate{.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO,
            .commandPool = pool, .level = VK_COMMAND_BUFFER_LEVEL_PRIMARY, .commandBufferCount = 1};
        Check(vkAllocateCommandBuffers(device, &allocate, &frame.cmd), "Allocate command buffer");
        const VkFenceCreateInfo fence{.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO, .flags = VK_FENCE_CREATE_SIGNALED_BIT};
        Check(vkCreateFence(device, &fence, nullptr, &frame.fence), "Create fence");
        const VkSemaphoreCreateInfo semaphore{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
        Check(vkCreateSemaphore(device, &semaphore, nullptr, &frame.acquired), "Create semaphore");
    }

    ImGui_ImplVulkan_InitInfo info{};
    info.ApiVersion = VK_API_VERSION_1_3;
    info.Instance = vk.instance; info.PhysicalDevice = vk.physical; info.Device = device;
    info.QueueFamily = vk.family; info.Queue = queue;
    info.DescriptorPoolSize = 512; // one set per texture: the save list alone shows a thumbnail for every save
    info.MinImageCount = 2; info.ImageCount = 3;
    info.UseDynamicRendering = true;
    info.PipelineInfoMain = DialogPipeline();
    if (hdr) info.CustomShaderFragCreateInfo = Hdr::OverlayShader(*hdr);
    info.CheckVkResultFn = [](VkResult result) { Check(result, "Dialog Vulkan operation"); };
    if (!ImGui_ImplVulkan_Init(&info)) throw std::runtime_error("Initialize dialog renderer");
    CreatePassResources(config);
    CreateOutputPipelines();
    {
        std::scoped_lock lock(flip_mutex);
        presenter_running = true;
    }
    thread = std::jthread(Run);
}
} // namespace Gow3::Presenter
