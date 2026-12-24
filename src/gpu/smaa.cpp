// SPDX-License-Identifier: GPL-2.0-or-later
// The pass after the scene's resolve (kSceneResolveOrbHash): the resolved scene before transparents, particles, post and
// HUD. SMAA 1x (smaa/smaa.comp) anti-aliases it there, its edges found in color and predicated by the depth; with MSAA,
// what the resolve averaged.
#include "gpu/renderer_impl.h"
#include "main/host.h"
#include <algorithm>
#include <array>
#include <cstring>
#include <format>

namespace Gpu {
namespace {
constexpr u32 kEdgesSpv[]{
#include "smaa0_spv.inc"
};
constexpr u32 kWeightsSpv[]{
#include "smaa1_spv.inc"
};
constexpr u32 kBlendSpv[]{
#include "smaa2_spv.inc"
};
constexpr u32 kEdgesMsSpv[]{
#include "smaa3_spv.inc"
};
constexpr u8 kAreaTex[]{  // 160x560 RG8
#include "smaa_area_tex.inc"
};
constexpr u8 kSearchTex[]{  // 64x16 R8
#include "smaa_search_tex.inc"
};
struct SmaaPush {
    float metrics[4];
    float subsample[4];
};
} // namespace

void Renderer::SetSmaa(bool on) {
    d->smaa.on = on && d->SetupSmaa();
    if (on && !d->smaa.on) Gow3::Log("SMAA unavailable: its setup failed");
}

bool Renderer::Impl::SetupSmaa() {
    if (smaa.layout) return true;
    constexpr VkDescriptorType kSampled = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kStorage = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    const VkDescriptorSetLayoutBinding b[]{{0, kSampled, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {1, kSampled, 1, VK_SHADER_STAGE_COMPUTE_BIT},
                                           {2, kStorage, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {3, kSampled, 1, VK_SHADER_STAGE_COMPUTE_BIT},
                                           {4, kStorage, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
    const VkDescriptorSetLayoutCreateInfo sci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr,
                                              VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, 5, b};
    if (vkCreateDescriptorSetLayout(dev, &sci, nullptr, &smaa.set) != VK_SUCCESS) return false;
    const VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(SmaaPush)};
    const VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &smaa.set, 1, &pc};
    if (vkCreatePipelineLayout(dev, &lci, nullptr, &smaa.layout) != VK_SUCCESS) return false;
    const std::span<const u32> code[]{kEdgesSpv, kWeightsSpv, kBlendSpv, kEdgesMsSpv};
    for (u32 k = 0; k < 4; ++k) {
        const VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, code[k].size_bytes(), code[k].data()};
        VkShaderModule mod = VK_NULL_HANDLE;
        if (vkCreateShaderModule(dev, &mi, nullptr, &mod) != VK_SUCCESS) return false;
        VkComputePipelineCreateInfo pci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main"};
        pci.layout = smaa.layout;
        const VkResult e = vkCreateComputePipelines(dev, pipeline_cache, 1, &pci, nullptr, &smaa.pass[k]);
        vkDestroyShaderModule(dev, mod, nullptr);
        if (e != VK_SUCCESS) return false;
    }
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(dev, &si, nullptr, &smaa.point) != VK_SUCCESS) return false;
    si.magFilter = si.minFilter = VK_FILTER_LINEAR;
    if (vkCreateSampler(dev, &si, nullptr, &smaa.linear) != VK_SUCCESS) return false;
    VkFormatProperties fp;
    vkGetPhysicalDeviceFormatProperties(pd, VK_FORMAT_R8G8_UNORM, &fp);
    if (!(fp.optimalTilingFeatures & VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT)) smaa.edges_fmt = VK_FORMAT_R8G8B8A8_UNORM;
    constexpr VkImageUsageFlags kLut = VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    smaa.area = MakeImage(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8_UNORM, 160, 560, 1, 1, VK_SAMPLE_COUNT_1_BIT, kLut, VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, true);
    smaa.search = MakeImage(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8_UNORM, 64, 16, 1, 1, VK_SAMPLE_COUNT_1_BIT, kLut, VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, true);
    if (!smaa.area.img || !smaa.search.img) return false;
    Buffer up = MakeBuffer(sizeof(kAreaTex) + sizeof(kSearchTex), VK_BUFFER_USAGE_TRANSFER_SRC_BIT, true, "smaa");
    if (!up.ptr) return FreeBuffer(up), false;
    std::memcpy(up.ptr, kAreaTex, sizeof(kAreaTex)), std::memcpy(up.ptr + sizeof(kAreaTex), kSearchTex, sizeof(kSearchTex));
    Once([&](VkCommandBuffer c) {
        ToGeneral(c, smaa.area.img, VK_IMAGE_ASPECT_COLOR_BIT), ToGeneral(c, smaa.search.img, VK_IMAGE_ASPECT_COLOR_BIT);
        const VkBufferImageCopy area{0, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {160, 560, 1}},
            search{sizeof(kAreaTex), 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {64, 16, 1}};
        vkCmdCopyBufferToImage(c, up.buf, smaa.area.img, VK_IMAGE_LAYOUT_GENERAL, 1, &area);
        vkCmdCopyBufferToImage(c, up.buf, smaa.search.img, VK_IMAGE_LAYOUT_GENERAL, 1, &search);
    });
    FreeBuffer(up);
    return true;
}

void Renderer::Impl::ResizeSmaa() {
    const u32 want = smaa.want.load(std::memory_order_relaxed), w = want & 0xFFFF, h = want >> 16;
    for (Tex* t : {&smaa.edges, &smaa.weights, &smaa.copy})
        if (t->img) graves.own.push_back(*t), *t = {};
    if (smaa.copy_srgb) graves.views.push_back(std::exchange(smaa.copy_srgb, VK_NULL_HANDLE));
    smaa.size = 0;
    // TRANSFER_DST: `fresh` clears them; the copy goes back to a scene with no storage usage by a transfer.
    constexpr VkImageUsageFlags kUsage = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    const auto make = [&](VkFormat fmt, VkImageUsageFlags usage, VkImageCreateFlags flags) {
        const Tex t = MakeImage(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, fmt, w, h, 1, 1, VK_SAMPLE_COUNT_1_BIT, usage, VK_IMAGE_ASPECT_COLOR_BIT, 1, flags, true);
        if (t.img) fresh.push_back({t.img, VK_IMAGE_ASPECT_COLOR_BIT});
        return t;
    };
    smaa.edges = make(smaa.edges_fmt, kUsage, 0);
    smaa.weights = make(VK_FORMAT_R8G8B8A8_UNORM, kUsage, 0);
    smaa.copy = make(VK_FORMAT_R8G8B8A8_UNORM, kUsage | VK_IMAGE_USAGE_TRANSFER_SRC_BIT, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT);
    if (smaa.copy.img)
        smaa.copy_srgb = View(smaa.copy.img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_SRGB, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, {}, smaa.copy.usage);
    if (smaa.edges.img && smaa.weights.img && smaa.copy_srgb) smaa.size = want;
    else Note(std::format("SMAA images of {}x{}: allocation failed", w, h));
}

void Renderer::Impl::DestroySmaa() {
    for (Tex* t : {&smaa.area, &smaa.search, &smaa.edges, &smaa.weights, &smaa.copy})
        if (t->img) FreeImage(*t);
    vkDestroyImageView(dev, smaa.copy_srgb, nullptr);
    for (VkPipeline p : smaa.pass) vkDestroyPipeline(dev, p, nullptr);
    vkDestroySampler(dev, smaa.linear, nullptr), vkDestroySampler(dev, smaa.point, nullptr);
    vkDestroyPipelineLayout(dev, smaa.layout, nullptr), vkDestroyDescriptorSetLayout(dev, smaa.set, nullptr);
}

const Renderer::Impl::Target* Renderer::Impl::SampledDepth(size_t from, const Target& scene) {
    std::scoped_lock lock(targets_lock);
    for (const auto& [key, t] : targets)
        if (t.fmt == VK_FORMAT_R32_SFLOAT && t.w == scene.w && t.h == scene.h &&
            std::any_of(draw_rts.begin() + std::min(from, draw_rts.size()), draw_rts.end(), [&](const auto& u) { return u.first == t.t.img; }))
            return &t;
    return nullptr;
}

void Renderer::Impl::SceneResolved(const Target& scene, const Target* hdr, const Target* depth, const Target* resolved_depth, u64 db_base,
                                   bool gl_clip, const float* tonemap) {
    if (!scene_resolve_logged.exchange(true, std::memory_order_relaxed))
        Gow3::Log(std::format("Renderer: scene resolve into {:#x} ({}x{}, format {}), depth {}", scene.base, scene.w, scene.h, int(scene.fmt),
                              depth ? std::format("{:#x} ({} samples)", depth->base, depth->samples) : "not found"));
    if (dlaa.on) return DlaaResolved(scene, hdr, resolved_depth, db_base, gl_clip, tonemap);
    // The scene: 8-bit RGBA written through an sRGB view (its image UNORM or SRGB).
    if (!smaa.on || !depth || (scene.fmt != VK_FORMAT_R8G8B8A8_UNORM && scene.fmt != VK_FORMAT_R8G8B8A8_SRGB)) return;
    if (const u32 size = scene.w | scene.h << 16; size != smaa.size) return smaa.want.store(size, std::memory_order_relaxed);
    const VkImageView z = depth->t.view;
    // Blended into the scene in place where it has storage usage, else into the copy, then copied back (Intel's SRGB).
    const bool direct = scene.t.usage & VK_IMAGE_USAGE_STORAGE_BIT;
    const VkImageView scene_unorm = TargetAttachment(scene, VK_FORMAT_R8G8B8A8_UNORM),
                      src = direct ? smaa.copy_srgb : TargetAttachment(scene, VK_FORMAT_R8G8B8A8_SRGB);
    if (!z || !scene_unorm || !src) return;
    EndRendering(true);  // the resolve's writes before the reads below
    const SmaaPush push{{1.f / scene.w, 1.f / scene.h, float(scene.w), float(scene.h)}, {}};
    vkCmdPushConstants(cmd, smaa.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push), dyn.pushed = false;
    constexpr VkImageLayout g = VK_IMAGE_LAYOUT_GENERAL;
    const auto run = [&](u32 k, const std::array<VkDescriptorImageInfo, 5>& in) {
        VkWriteDescriptorSet w[5];
        u32 n = 0;
        for (u32 b = 0; b < 5; ++b)
            if (in[b].imageView)
                w[n++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, b, 0, 1,
                          b == 2 || b == 4 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &in[b]};
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, smaa.pass[k == 0 && depth->samples > 1 ? 3 : k]);
        PushDescriptors(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, smaa.layout, 0, n, w);
        vkCmdDispatch(cmd, (scene.w + 7) / 8, (scene.h + 7) / 8, 1);
        if (k < 2)
            StageBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT,
                         VK_ACCESS_2_SHADER_SAMPLED_READ_BIT | VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT);
    };
    run(0, {{{smaa.point, scene_unorm, g}, {smaa.point, z, g}, {{}, smaa.edges.view, g}, {}, {{}, smaa.copy.view, g}}});
    run(1, {{{smaa.linear, smaa.edges.view, g}, {smaa.linear, smaa.area.view, g}, {{}, smaa.weights.view, g}, {smaa.point, smaa.search.view, g}, {}}});
    run(2, {{{smaa.linear, src, g}, {smaa.linear, smaa.weights.view, g}, {{}, direct ? scene_unorm : smaa.copy.view, g}, {}, {}}});
    if (!direct) {
        StageBarrier(cmd, VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, VK_ACCESS_2_SHADER_STORAGE_WRITE_BIT, VK_PIPELINE_STAGE_2_COPY_BIT,
                     VK_ACCESS_2_TRANSFER_READ_BIT);
        const VkImageCopy ic{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {scene.w, scene.h, 1}};
        vkCmdCopyImage(cmd, smaa.copy.img, g, scene.t.img, g, 1, &ic);
    }
    Add(hz.w, scene.t.img), Barrier(cmd, true);  // before what follows draws over the scene or samples it
}

} // namespace Gpu
