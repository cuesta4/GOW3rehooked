// SPDX-License-Identifier: GPL-2.0-or-later
// AMD FSR SDK 2.4. The signed Vulkan upscaler picks the provider for this device. Linux has no such library and
// links FSR 3.1.4 from the FidelityFX SDK source behind the same API (externals/fidelityfx-fsr3).
#include "gpu/renderer_impl.h"
#include "gpu/device.h"
#include "main/host.h"
#include "patches/extras.h"
#include <algorithm>
#include <limits>
#include "externals/fidelityfx/api/include/vk/ffx_api_vk.h"
#include "externals/fidelityfx/upscalers/include/ffx_upscale.h"
#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace Gpu {
namespace {
PfnFfxCreateContext create_context;
PfnFfxDestroyContext destroy_context;
PfnFfxQuery query;
PfnFfxDispatch dispatch;

// The renderer keeps images in GENERAL. The SDK samples in SHADER_READ_ONLY_OPTIMAL
// and returns each image in the state we supplied. Storage outputs stay in GENERAL.
void SampleInputs(VkCommandBuffer cmd, std::span<VkImageMemoryBarrier2> images, bool restore) {
    for (auto& b : images) {
        b.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2;
        b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        b.srcStageMask = VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT;
        b.srcAccessMask = VK_ACCESS_2_MEMORY_WRITE_BIT;
        b.dstStageMask = VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT;
        b.dstAccessMask = VK_ACCESS_2_SHADER_SAMPLED_READ_BIT;
        b.oldLayout = VK_IMAGE_LAYOUT_GENERAL;
        b.newLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
        if (restore) {
            std::swap(b.oldLayout, b.newLayout);
            std::swap(b.srcStageMask, b.dstStageMask);
            std::swap(b.srcAccessMask, b.dstAccessMask);
            b.dstAccessMask |= VK_ACCESS_2_MEMORY_READ_BIT;
        }
    }
    VkDependencyInfo info{VK_STRUCTURE_TYPE_DEPENDENCY_INFO};
    info.imageMemoryBarrierCount = u32(images.size()), info.pImageMemoryBarriers = images.data();
    vkCmdPipelineBarrier2(cmd, &info);
}

FfxApiResource FsrImage(VkImage image, VkFormat format, FfxApiDimensions2D size, bool output = false) {
    VkImageCreateInfo ci{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
    ci.imageType = VK_IMAGE_TYPE_2D, ci.format = format, ci.extent = {size.width, size.height, 1};
    ci.mipLevels = ci.arrayLayers = 1;
    ci.usage = output ? VK_IMAGE_USAGE_STORAGE_BIT : VK_IMAGE_USAGE_SAMPLED_BIT;
    return ffxApiGetResourceVK(image, ffxApiGetImageResourceDescriptionVK(image, ci, 0),
                               output ? FFX_API_RESOURCE_STATE_UNORDERED_ACCESS : FFX_API_RESOURCE_STATE_COMPUTE_READ);
}
} // namespace

bool Renderer::LoadFsr() {
    static const bool loaded = [] {
#ifdef _WIN32
        HMODULE lib = LoadLibraryW((Gow3::DllDirectory() / L"amd_fidelityfx_upscaler_vk.dll").c_str());
        if (!lib) lib = LoadLibraryW((Gow3::ExecutableDirectory() / L"amd_fidelityfx_upscaler_vk.dll").c_str());  // a copy placed by hand
        if (lib) {
            create_context = reinterpret_cast<PfnFfxCreateContext>(GetProcAddress(lib, "ffxCreateContext"));
            destroy_context = reinterpret_cast<PfnFfxDestroyContext>(GetProcAddress(lib, "ffxDestroyContext"));
            query = reinterpret_cast<PfnFfxQuery>(GetProcAddress(lib, "ffxQuery"));
            dispatch = reinterpret_cast<PfnFfxDispatch>(GetProcAddress(lib, "ffxDispatch"));
            if (create_context && destroy_context && query && dispatch) return true;
        }
        Gow3::Log("FSR unavailable: amd_fidelityfx_upscaler_vk.dll (AMD FSR SDK 2.4) is missing from _rehooked_/dlls");
        return false;
#else
        void* lib = dlopen((Gow3::DllDirectory() / "amd_fidelityfx_upscaler_vk.so").c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!lib) lib = dlopen((Gow3::GameDirectory() / "_rehooked_" / "dlls" / "amd_fidelityfx_upscaler_vk.so").c_str(), RTLD_NOW | RTLD_LOCAL);
        if (!lib) lib = dlopen((Gow3::ExecutableDirectory() / "amd_fidelityfx_upscaler_vk.so").c_str(), RTLD_NOW | RTLD_LOCAL);
        if (lib) {
            create_context = reinterpret_cast<PfnFfxCreateContext>(dlsym(lib, "ffxCreateContext"));
            destroy_context = reinterpret_cast<PfnFfxDestroyContext>(dlsym(lib, "ffxDestroyContext"));
            query = reinterpret_cast<PfnFfxQuery>(dlsym(lib, "ffxQuery"));
            dispatch = reinterpret_cast<PfnFfxDispatch>(dlsym(lib, "ffxDispatch"));
            if (create_context && destroy_context && query && dispatch) {
                Gow3::Log("FSR: loaded external amd_fidelityfx_upscaler_vk.so");
                return true;
            }
            dlclose(lib);
        }
        // Fallback: FSR 3.1.4 built from the FidelityFX SDK source (externals/fidelityfx-fsr3).
        create_context = ffxCreateContext, destroy_context = ffxDestroyContext, query = ffxQuery, dispatch = ffxDispatch;
        return true;
#endif
    }();
    return loaded;
}

const std::vector<Renderer::FsrVersion>& Renderer::FsrVersions() {
    static const std::vector<FsrVersion> versions = [] {
        std::vector<FsrVersion> out;
        const auto& vk = Gow3::Vulkan::Get();
        if (!vk.device || !LoadFsr()) return out;
        VkDeviceContext device{vk.device, vk.physical, vkGetDeviceProcAddr};
        u64 count = 0;
        ffxQueryDescGetVersions q{{FFX_API_QUERY_DESC_TYPE_GET_VERSIONS}, FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, &device, &count};
        if (query(nullptr, &q.header) != FFX_API_RETURN_OK || !count) return out;
        std::vector<u64> ids(count);
        std::vector<const char*> names(count);
        q.versionIds = ids.data(), q.versionNames = names.data();
        if (query(nullptr, &q.header) != FFX_API_RETURN_OK) return out;
        std::string listed;
        for (u64 i = 0; i < count; ++i)
            if (names[i] && *names[i]) out.push_back({ids[i], names[i]}), listed += std::format(" {}", names[i]);
        Gow3::Log(std::format("FSR: versions offered for this GPU:{}", listed));
        return out;
    }();
    return versions;
}

struct Renderer::Impl::Fsr {
    ffxContext context{};
    ffxCreateContextDescUpscaleVersion version{{FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE_VERSION}, FFX_UPSCALER_VERSION};
    ffxCreateBackendVKDesc backend{{FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK, &version.header}};
    ffxCreateContextDescUpscale desc{{FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE, &backend.header}};
    float near_plane{}, far_plane{}, fov{};
    u32 version_gen = ~0u;           // Extras::FsrVersionGeneration last read
    u64 wanted = 0, created_with = 0;  // override version id (0: the SDK's choice)
};

void Renderer::Impl::SetupFsr() {
    dlaa.fsr = new Fsr{};
    dlaa.fsr->backend.deviceContext = {dev, pd, vkGetDeviceProcAddr};
}

void Renderer::Impl::DestroyFsr() {
    Fsr* f = std::exchange(dlaa.fsr, nullptr);
    if (f->context) destroy_context(&f->context, nullptr);
    if (dlaa.opaque.img) FreeImage(dlaa.opaque);
    if (dlaa.reactive.img) FreeImage(dlaa.reactive);
    delete f;
}

bool Renderer::Impl::FsrResolved(const Target& scene, bool gl_clip) {
    auto& f = *dlaa.fsr;
    const auto& c = dlaa.camera;
    // Solve z_ndc = (P[10] * z + P[14]) / (P[11] * z) at the two clip planes.
    if (!c.projection_w || !c.projection_y) return false;
    f.near_plane = std::abs(c.projection_offset / ((gl_clip ? -c.projection_w : 0.f) - c.projection_z));
    const bool infinite = c.projection_w == c.projection_z;
    f.far_plane = infinite ? std::numeric_limits<float>::max() : std::abs(c.projection_offset / (c.projection_w - c.projection_z));
    f.fov = 2.f * std::atan(std::abs(c.projection_w / c.projection_y));
    if (!(f.near_plane > 0 && f.far_plane > f.near_plane && f.fov > 0)) return false;
    const u32 flags = FFX_UPSCALE_ENABLE_NON_LINEAR_COLORSPACE | (infinite ? FFX_UPSCALE_ENABLE_DEPTH_INFINITE : 0);
    if (const u32 gen = Gow3::Extras::FsrVersionGeneration(); gen != f.version_gen) {  // the menu's Version row, live
        f.version_gen = gen;
        const std::string name = Gow3::Extras::FsrVersion();
        const auto& versions = FsrVersions();
        const auto it = std::ranges::find(versions, name, &FsrVersion::name);
        f.wanted = it != versions.end() ? it->id : 0;
        if (it == versions.end() && name != "auto") Gow3::Log(std::format("FSR: version {} is not offered for this GPU; the SDK picks one", name));
    }
    if (!f.context || f.desc.maxRenderSize.width != scene.w || f.desc.maxRenderSize.height != scene.h || f.desc.flags != flags ||
        f.created_with != f.wanted) {
        if (f.context) {
            WaitDeviceIdle();
            destroy_context(&f.context, nullptr);
            for (auto* t : {&dlaa.opaque, &dlaa.reactive})
                if (t->img) graves.own.push_back(std::exchange(*t, {}));
        }
        f.desc.maxRenderSize = {scene.w, scene.h};
        f.desc.maxUpscaleSize = {dlaa.out_w, dlaa.out_h};
        f.desc.flags = flags;
        ffxOverrideVersion forced{{FFX_API_DESC_TYPE_OVERRIDE_VERSION}, f.wanted};
        f.version.header.pNext = f.wanted ? &forced.header : nullptr;
        auto rc = create_context(&f.context, &f.desc.header, nullptr);
        if (rc != FFX_API_RETURN_OK && f.wanted) {
            Gow3::Log(std::format("FSR: the selected version failed to start ({}); the SDK picks one", rc));
            f.version.header.pNext = nullptr, f.wanted = 0;
            rc = create_context(&f.context, &f.desc.header, nullptr);
        }
        f.version.header.pNext = nullptr, f.created_with = f.wanted;
        if (rc != FFX_API_RETURN_OK) {
            Gow3::Log(std::format("FSR disabled: Vulkan context creation failed ({})", rc));
            dlaa.on = false;
            return false;
        }
        dlaa.have_last = false;
        dlaa.feat_w = scene.w, dlaa.feat_h = scene.h;  // the render size the SR post-chain redirects match (vk_gpu.cpp)
        ffxQueryGetProviderVersion provider{{FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION}};
        query(&f.context, &provider.header);
        ffxQueryDescUpscaleGetResourceRequirements req{{FFX_API_QUERY_DESC_TYPE_UPSCALE_GET_RESOURCE_REQUIREMENTS}};
        const bool mask = dlaa.motion_reactive && query(&f.context, &req.header) == FFX_API_RETURN_OK &&
                          ((req.required_resources | req.optional_resources) & FFX_API_QUERY_RESOURCE_INPUT_REACTIVEMASK);
        if (mask) {
            const auto make = [&](VkFormat format, VkImageUsageFlags usage) {
                return MakeImage(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, format, scene.w, scene.h, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                                 usage | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, true);
            };
            dlaa.opaque = make(VK_FORMAT_R8G8B8A8_UNORM, VK_IMAGE_USAGE_TRANSFER_DST_BIT);
            dlaa.reactive = make(VK_FORMAT_R8_UNORM, VK_IMAGE_USAGE_STORAGE_BIT);
            if (!dlaa.opaque.img || !dlaa.reactive.img) {
                if (dlaa.opaque.img) FreeImage(dlaa.opaque);
                if (dlaa.reactive.img) FreeImage(dlaa.reactive);
                dlaa.opaque = dlaa.reactive = {};
            } else {
                EndRendering();
                ToGeneral(cmd, dlaa.opaque.img, VK_IMAGE_ASPECT_COLOR_BIT);
                ToGeneral(cmd, dlaa.reactive.img, VK_IMAGE_ASPECT_COLOR_BIT);
            }
        }
        Gow3::Log(std::format("FSR: {} Vulkan, {}x{} -> {}x{}, reactive mask {}, near {}, far {}, vertical FOV {} rad",
                              provider.versionName ? provider.versionName : "default", scene.w, scene.h, dlaa.out_w, dlaa.out_h,
                              dlaa.reactive.img ? "on" : "off", f.near_plane, f.far_plane, f.fov));
    }
    // Save the opaque resolve for the motion shader to compare with the post-transparency scene.
    if (dlaa.reactive.img) {
        EndRendering();
        const VkImageCopy copy{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {scene.w, scene.h, 1}};
        vkCmdCopyImage(cmd, scene.t.img, VK_IMAGE_LAYOUT_GENERAL, dlaa.opaque.img, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        Barrier(cmd, true);  // finish reading the opaque scene before blending transparency over it
    }
    return true;
}

bool Renderer::Impl::FsrEvaluate(const Target& scene, const Target& depth, const Tex& output, bool reset) {
    auto& f = *dlaa.fsr;
    const auto size = f.desc.maxRenderSize;
    const auto& c = dlaa.camera;
    ffxDispatchDescUpscale up{{FFX_API_DISPATCH_DESC_TYPE_UPSCALE}};
    up.commandList = cmd;
    up.renderSize = size, up.upscaleSize = f.desc.maxUpscaleSize;
    up.color = FsrImage(scene.t.img, VK_FORMAT_R8G8B8A8_UNORM, size);
    up.depth = FsrImage(depth.t.img, depth.fmt, size);
    up.motionVectors = FsrImage(dlaa.mv.img, VK_FORMAT_R16G16_SFLOAT, size);
    up.output = FsrImage(output.img, VK_FORMAT_R8G8B8A8_UNORM, up.upscaleSize, true);
    up.jitterOffset = {c.jitter_x * scene.w * .5f, -c.jitter_y * scene.h * .5f};
    up.motionVectorScale = {1.f, 1.f};
    up.frameTimeDelta = dlaa.frame_ms, up.preExposure = 1.f, up.reset = reset;
    up.cameraNear = f.near_plane, up.cameraFar = f.far_plane, up.cameraFovAngleVertical = f.fov;
    up.viewSpaceToMetersFactor = 1.f;
    up.flags = FFX_UPSCALE_FLAG_NON_LINEAR_COLOR_SRGB;

    VkImageMemoryBarrier2 inputs[4]{};
    u32 n = 0;
    const auto add = [&](VkImage img, VkImageAspectFlags aspect = VK_IMAGE_ASPECT_COLOR_BIT) {
        auto& b = inputs[n++];
        b.image = img, b.subresourceRange = {aspect, 0, 1, 0, 1};
    };
    add(scene.t.img);
    add(depth.t.img, VK_IMAGE_ASPECT_DEPTH_BIT | (depth.stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0));
    add(dlaa.mv.img);
    if (dlaa.reactive.img) {
        add(dlaa.reactive.img);
        up.reactive = FsrImage(dlaa.reactive.img, VK_FORMAT_R8_UNORM, size);
    }
    SampleInputs(cmd, {inputs, n}, false);
    TempLabel(cmd, "FSR upscale");
    const auto rc = dispatch(&f.context, &up.header);
    TempLabelEnd(cmd);
    SampleInputs(cmd, {inputs, n}, true);
    if (rc != FFX_API_RETURN_OK) Gow3::Log(std::format("FSR disabled: upscale dispatch failed ({})", rc));
    return rc == FFX_API_RETURN_OK;
}
} // namespace Gpu
