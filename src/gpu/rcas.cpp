// SPDX-License-Identifier: GPL-2.0-or-later
// Sharpening with AMD's RCAS (rcas/rcas.comp), before the HUD: of DLSS's output (dlaa.cpp), or of the scene itself with
// no temporal upscaler (Draw). FSR runs its own RCAS (fsr.cpp).
#include "gpu/renderer_impl.h"
#include "main/host.h"
#include "patches/extras.h"
#include <format>

namespace Gpu {
namespace {
constexpr u32 kRcasSpv[]{
#include "rcas_spv.inc"
};
} // namespace

bool Renderer::Impl::SetupRcas() {
    if (std::exchange(rcas.tried, true)) return rcas.pipeline;
    const VkDescriptorSetLayoutBinding b[]{{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_COMPUTE_BIT},
                                           {1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
    const VkDescriptorSetLayoutCreateInfo sci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr,
                                              VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, 2, b};
    const VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(float)};
    const VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &rcas.set, 1, &pc};
    const VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kRcasSpv), kRcasSpv};
    const VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};  // the shader only fetches texels
    VkShaderModule mod = VK_NULL_HANDLE;
    if (vkCreateDescriptorSetLayout(dev, &sci, nullptr, &rcas.set) == VK_SUCCESS && vkCreatePipelineLayout(dev, &lci, nullptr, &rcas.layout) == VK_SUCCESS &&
        vkCreateSampler(dev, &si, nullptr, &rcas.sampler) == VK_SUCCESS && vkCreateShaderModule(dev, &mi, nullptr, &mod) == VK_SUCCESS) {
        VkComputePipelineCreateInfo pci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main"};
        pci.layout = rcas.layout;
        if (vkCreateComputePipelines(dev, pipeline_cache, 1, &pci, nullptr, &rcas.pipeline) != VK_SUCCESS) rcas.pipeline = VK_NULL_HANDLE;
        vkDestroyShaderModule(dev, mod, nullptr);
    }
    if (!rcas.pipeline) Gow3::Log("Sharpening unavailable: its setup failed");
    return rcas.pipeline;
}

void Renderer::Impl::ResizeRcas(u32 size) {
    if (rcas.image.img) graves.own.push_back(std::exchange(rcas.image, {}));
    rcas.size = 0;
    if (!size || !SetupRcas()) return;
    const u32 w = size & 0xFFFF, h = size >> 16;
    rcas.image = MakeImage(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, w, h, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                           VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                           VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, true);
    if (!rcas.image.img) return Note(std::format("sharpening image of {}x{}: allocation failed", w, h));
    fresh.push_back({rcas.image.img, VK_IMAGE_ASPECT_COLOR_BIT});
    rcas.size = size;
}

void Renderer::Impl::DestroyRcas() {
    if (rcas.image.img) FreeImage(rcas.image);
    vkDestroyPipeline(dev, rcas.pipeline, nullptr), vkDestroySampler(dev, rcas.sampler, nullptr);
    vkDestroyPipelineLayout(dev, rcas.layout, nullptr), vkDestroyDescriptorSetLayout(dev, rcas.set, nullptr);
}

bool Renderer::Impl::SharpenReady(u32 w, u32 h) {
    if (!Gow3::Extras::Sharpness()) return false;
    const u32 size = w | h << 16;
    if (size != rcas.size) rcas.want.store(size, std::memory_order_relaxed);
    return size == rcas.size;
}

void Renderer::Impl::Sharpen(VkImageView from, VkImageView to, u32 w, u32 h) {
    const float strength = float(Gow3::Extras::Sharpness()) * 0.01f;
    vkCmdPushConstants(cmd, rcas.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(strength), &strength), dyn.pushed = false;
    const VkDescriptorImageInfo in{rcas.sampler, from, VK_IMAGE_LAYOUT_GENERAL}, out{VK_NULL_HANDLE, to, VK_IMAGE_LAYOUT_GENERAL};
    const VkWriteDescriptorSet writes[]{
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &in},
        {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, 1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, &out}};
    TempLabel(cmd, "Sharpening (RCAS)");
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, rcas.pipeline);
    PushDescriptors(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, rcas.layout, 0, u32(std::size(writes)), writes);
    vkCmdDispatch(cmd, (w + 7) / 8, (h + 7) / 8, 1);
    TempLabelEnd(cmd);
}

void Renderer::Impl::SharpenScene(const Target& scene) {
    if (scene.samples != 1 || (scene.fmt != VK_FORMAT_R8G8B8A8_UNORM && scene.fmt != VK_FORMAT_R8G8B8A8_SRGB) || !SharpenReady(scene.w, scene.h)) return;
    const VkImageView view = TargetAttachment(scene, VK_FORMAT_R8G8B8A8_UNORM);
    if (!view) return;
    EndRendering(true);  // the scene's writes before the reads below
    Sharpen(view, rcas.image.view, scene.w, scene.h);
    StageBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
                 VK_ACCESS_2_TRANSFER_READ_BIT);
    const VkImageCopy ic{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {scene.w, scene.h, 1}};
    vkCmdCopyImage(cmd, rcas.image.img, VK_IMAGE_LAYOUT_GENERAL, scene.t.img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
    Add(hz.w, scene.t.img), Barrier(cmd, true);  // before what follows draws over the scene or samples it
}

} // namespace Gpu
