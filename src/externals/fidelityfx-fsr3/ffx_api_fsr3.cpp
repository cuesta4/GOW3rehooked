// SPDX-License-Identifier: MIT
// The FFX API entry points gpu/fsr.cpp calls (AMD FSR SDK 2.4 headers in ../fidelityfx) over the FSR 3.1.4 upscaler
// built from source, for Linux where AMD ships no library. Adapted from FidelityFX SDK v1.1.4
// ffx-api/src/ffx_provider_fsr3upscale.cpp, Copyright (C) 2024 Advanced Micro Devices, Inc. (LICENSE.txt). Only the
// descriptors fsr.cpp uses are handled; allocation callbacks are ignored.
#include <cstdlib>
#include <cstring>
#include <new>
#include "../fidelityfx/api/include/ffx_api.h"
#include "../fidelityfx/api/include/vk/ffx_api_vk.h"
#include "../fidelityfx/upscalers/include/ffx_upscale.h"
#define VkDeviceContext Fsr3VkDeviceContext  // ffx_api_vk.h above declares the same struct
#include <FidelityFX/host/backends/vk/ffx_vk.h>
#undef VkDeviceContext
#include <FidelityFX/host/ffx_fsr3upscaler.h>

namespace {
static_assert(FFX_FSR3UPSCALER_VERSION_MAJOR == 3 && FFX_FSR3UPSCALER_VERSION_MINOR == 1 && FFX_FSR3UPSCALER_VERSION_PATCH == 4);
constexpr uint64_t kVersionId = 0xF5A5CA1Eull << 32 | FFX_SDK_MAKE_VERSION(3, 1, 4);  // the SDK provider's id
constexpr const char* kVersionName = "3.1.4";
// The shaders are built for these options only (shader_blobs.cpp).
constexpr uint32_t kUnsupported = FFX_UPSCALE_ENABLE_HIGH_DYNAMIC_RANGE | FFX_UPSCALE_ENABLE_DISPLAY_RESOLUTION_MOTION_VECTORS |
                                  FFX_UPSCALE_ENABLE_MOTION_VECTORS_JITTER_CANCELLATION | FFX_UPSCALE_ENABLE_DEPTH_INVERTED;

struct Context {
    FfxInterface backend{};
    alignas(16) FfxFsr3UpscalerContext fsr{};  // a uint32_t array the SDK casts to its private context
    FfxResourceInternal shared[3]{};  // dilated depth, dilated motion vectors, reconstructed previous nearest depth
    int shared_count = 0;
    void* scratch = nullptr;
    bool created = false;
};

void Destroy(Context* c) {
    for (int i = 0; i < c->shared_count; ++i) c->backend.fpDestroyResource(&c->backend, c->shared[i], 0);
    if (c->created) ffxFsr3UpscalerContextDestroy(&c->fsr);
    std::free(c->scratch);
    delete c;
}

FfxResource Convert(const FfxApiResource& in) {
    static_assert(sizeof(FfxResourceDescription) == sizeof(FfxApiResourceDescription));
    FfxResource out{};
    out.resource = in.resource;
    std::memcpy(&out.description, &in.description, sizeof out.description);
    out.state = static_cast<FfxResourceStates>(in.state);
    return out;
}
} // namespace

// ffx_vk.cpp's interface points at the frame generation swap chain, which this build leaves out.
FfxErrorCode ffxSetFrameGenerationConfigToSwapchainVK(FfxFrameGenerationConfig const*) { return FFX_ERROR_INVALID_ARGUMENT; }

ffxReturnCode_t ffxCreateContext(ffxContext* context, ffxCreateContextDescHeader* header, const ffxAllocationCallbacks*) {
    if (!context || !header || header->type != FFX_API_CREATE_CONTEXT_DESC_TYPE_UPSCALE) return FFX_API_RETURN_ERROR_PARAMETER;
    const auto& desc = *reinterpret_cast<const ffxCreateContextDescUpscale*>(header);
    const ffxCreateBackendVKDesc* vk = nullptr;
    for (auto* it = header->pNext; it; it = it->pNext) {
        if (it->type == FFX_API_CREATE_CONTEXT_DESC_TYPE_BACKEND_VK) vk = reinterpret_cast<const ffxCreateBackendVKDesc*>(it);
        if (it->type == FFX_API_DESC_TYPE_OVERRIDE_VERSION && reinterpret_cast<const ffxOverrideVersion*>(it)->versionId != kVersionId)
            return FFX_API_RETURN_NO_PROVIDER;
    }
    if (!vk || (desc.flags & kUnsupported)) return FFX_API_RETURN_ERROR_PARAMETER;
    *context = nullptr;
    auto* c = new (std::nothrow) Context{};
    if (!c) return FFX_API_RETURN_ERROR_MEMORY;
    Fsr3VkDeviceContext device{vk->deviceContext.vkDevice, vk->deviceContext.vkPhysicalDevice, vk->deviceContext.vkDeviceProcAddr};
    const size_t size = ffxGetScratchMemorySizeVK(device.vkPhysicalDevice, 1);
    c->scratch = std::calloc(1, size);
    FfxFsr3UpscalerContextDescription init{};
    init.flags = (desc.flags & FFX_UPSCALE_ENABLE_DEPTH_INFINITE ? FFX_FSR3UPSCALER_ENABLE_DEPTH_INFINITE : 0) |
                 (desc.flags & FFX_UPSCALE_ENABLE_AUTO_EXPOSURE ? FFX_FSR3UPSCALER_ENABLE_AUTO_EXPOSURE : 0) |
                 (desc.flags & FFX_UPSCALE_ENABLE_DYNAMIC_RESOLUTION ? FFX_FSR3UPSCALER_ENABLE_DYNAMIC_RESOLUTION : 0) |
                 (desc.flags & FFX_UPSCALE_ENABLE_DEBUG_CHECKING ? FFX_FSR3UPSCALER_ENABLE_DEBUG_CHECKING : 0);
    init.maxRenderSize = {desc.maxRenderSize.width, desc.maxRenderSize.height};
    init.maxUpscaleSize = {desc.maxUpscaleSize.width, desc.maxUpscaleSize.height};
    init.fpMessage = reinterpret_cast<FfxFsr3UpscalerMessage>(desc.fpMessage);
    if (!c->scratch || ffxGetInterfaceVK(&c->backend, ffxGetDeviceVK(&device), c->scratch, size, 1) != FFX_OK ||
        (init.backendInterface = c->backend, ffxFsr3UpscalerContextCreate(&c->fsr, &init)) != FFX_OK) {
        Destroy(c);
        return FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    }
    c->created = true;
    // The provider owns the resources FSR 3 shares with frame generation (unused here).
    FfxFsr3UpscalerSharedResourceDescriptions shared{};
    if (ffxFsr3UpscalerGetSharedResourceDescriptions(&c->fsr, &shared) != FFX_OK) return Destroy(c), FFX_API_RETURN_ERROR_RUNTIME_ERROR;
    const FfxCreateResourceDescription* descs[3]{&shared.dilatedDepth, &shared.dilatedMotionVectors, &shared.reconstructedPrevNearestDepth};
    for (auto* d : descs) {
        if (c->backend.fpCreateResource(&c->backend, d, 0, &c->shared[c->shared_count]) != FFX_OK) return Destroy(c), FFX_API_RETURN_ERROR_RUNTIME_ERROR;
        ++c->shared_count;
    }
    *context = c;
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t ffxDestroyContext(ffxContext* context, const ffxAllocationCallbacks*) {
    if (!context || !*context) return FFX_API_RETURN_ERROR_PARAMETER;
    Destroy(static_cast<Context*>(*context));
    *context = nullptr;
    return FFX_API_RETURN_OK;
}

ffxReturnCode_t ffxQuery(ffxContext* context, ffxQueryDescHeader* header) {
    if (!header) return FFX_API_RETURN_ERROR_PARAMETER;
    switch (header->type) {
    case FFX_API_QUERY_DESC_TYPE_GET_VERSIONS: {
        auto& q = *reinterpret_cast<ffxQueryDescGetVersions*>(header);
        if ((q.createDescType & FFX_API_EFFECT_MASK) != FFX_API_EFFECT_ID_UPSCALE || !q.outputCount) {
            if (q.outputCount) *q.outputCount = 0;
            return FFX_API_RETURN_OK;
        }
        if (*q.outputCount && q.versionIds) q.versionIds[0] = kVersionId;
        if (*q.outputCount && q.versionNames) q.versionNames[0] = kVersionName;
        *q.outputCount = 1;
        return FFX_API_RETURN_OK;
    }
    case FFX_API_QUERY_DESC_TYPE_GET_PROVIDER_VERSION: {
        auto& q = *reinterpret_cast<ffxQueryGetProviderVersion*>(header);
        if (!context || !*context) return FFX_API_RETURN_ERROR_PARAMETER;
        q.versionId = kVersionId, q.versionName = kVersionName;
        return FFX_API_RETURN_OK;
    }
    case FFX_API_QUERY_DESC_TYPE_UPSCALE_GET_RESOURCE_REQUIREMENTS: {
        auto& q = *reinterpret_cast<ffxQueryDescUpscaleGetResourceRequirements*>(header);
        q.required_resources = FFX_API_QUERY_RESOURCE_INPUT_COLOR | FFX_API_QUERY_RESOURCE_INPUT_DEPTH | FFX_API_QUERY_RESOURCE_INPUT_MV;
        q.optional_resources = FFX_API_QUERY_RESOURCE_INPUT_EXPOSURE | FFX_API_QUERY_RESOURCE_INPUT_REACTIVEMASK |
                               FFX_API_QUERY_RESOURCE_INPUT_TRANSPARENCYCOMPOSITION;
        return FFX_API_RETURN_OK;
    }
    default:
        return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    }
}

ffxReturnCode_t ffxDispatch(ffxContext* context, const ffxDispatchDescHeader* header) {
    if (!context || !*context || !header) return FFX_API_RETURN_ERROR_PARAMETER;
    if (header->type != FFX_API_DISPATCH_DESC_TYPE_UPSCALE) return FFX_API_RETURN_ERROR_UNKNOWN_DESCTYPE;
    auto& c = *static_cast<Context*>(*context);
    const auto& d = *reinterpret_cast<const ffxDispatchDescUpscale*>(header);
    FfxFsr3UpscalerDispatchDescription p{};
    p.commandList = d.commandList;
    p.color = Convert(d.color), p.depth = Convert(d.depth), p.motionVectors = Convert(d.motionVectors);
    p.exposure = Convert(d.exposure), p.reactive = Convert(d.reactive);
    p.transparencyAndComposition = Convert(d.transparencyAndComposition), p.output = Convert(d.output);
    p.jitterOffset = {d.jitterOffset.x, d.jitterOffset.y};
    p.motionVectorScale = {d.motionVectorScale.x, d.motionVectorScale.y};
    p.renderSize = {d.renderSize.width, d.renderSize.height};
    p.upscaleSize = {d.upscaleSize.width, d.upscaleSize.height};
    p.enableSharpening = d.enableSharpening, p.sharpness = d.sharpness;
    p.frameTimeDelta = d.frameTimeDelta, p.preExposure = d.preExposure, p.reset = d.reset;
    p.cameraNear = d.cameraNear, p.cameraFar = d.cameraFar, p.cameraFovAngleVertical = d.cameraFovAngleVertical;
    p.viewSpaceToMetersFactor = d.viewSpaceToMetersFactor;
    p.flags = d.flags & FFX_UPSCALE_FLAG_DRAW_DEBUG_VIEW ? FFX_FSR3UPSCALER_DISPATCH_DRAW_DEBUG_VIEW : 0;
    p.dilatedDepth = c.backend.fpGetResource(&c.backend, c.shared[0]);
    p.dilatedMotionVectors = c.backend.fpGetResource(&c.backend, c.shared[1]);
    p.reconstructedPrevNearestDepth = c.backend.fpGetResource(&c.backend, c.shared[2]);
    return ffxFsr3UpscalerContextDispatch(&c.fsr, &p) == FFX_OK ? FFX_API_RETURN_OK : FFX_API_RETURN_ERROR_RUNTIME_ERROR;
}
