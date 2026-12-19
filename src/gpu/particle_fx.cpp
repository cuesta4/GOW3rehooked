// SPDX-License-Identifier: GPL-2.0-or-later
#include "gpu/renderer_impl.h"

namespace Gpu {
namespace {
// Filter premultiplied color or displacement together with coverage.
constexpr char kFxResolve[] = R"(#version 460
#extension GL_EXT_nonuniform_qualifier : require
layout(set = 0, binding = 0) uniform texture2D tex[];
layout(set = 0, binding = 18) uniform sampler smp[];
#define SOURCE(t, s) sampler2D(tex[nonuniformEXT(t)], smp[nonuniformEXT(s)])
layout(push_constant) uniform Params {
    uvec2 layers;
    uint linearSampler, grab, grabSampler, swizzle;
    uvec2 extent;
    vec4 transform, bounds;
} pc;
layout(location = 0) out vec4 color;
#if TWO_TARGETS
layout(location = 1) out vec4 other;
#endif
void main() {
    vec2 p = gl_FragCoord.xy;
    vec2 uv = clamp(p * 0.5, pc.bounds.xy, pc.bounds.zw) / vec2(textureSize(SOURCE(pc.layers.x, pc.linearSampler), 0));
    vec4 f = textureLod(SOURCE(pc.layers.x, pc.linearSampler), uv, 0.0);
#if TWO_TARGETS
    other = textureLod(SOURCE(pc.layers.y, pc.linearSampler), uv, 0.0);
    if (max(f.a, other.a) <= 0.0) discard;
    color = f;
#else
    if (pc.grab == 0u) {
        if (f.a <= 0.0) discard;
        color = f;
        return;
    }
    // Front2 stores transmittance to the fourth power. Undo it only for the final coverage.
    if (f.a >= 1.0) discard;
    float weight = 1.0 - f.a;
    f.a = 1.0 - sqrt(sqrt(f.a));
    vec2 base = pc.transform.xy * p + pc.transform.zw;
    base.y = 1.0 - base.y;
    vec2 g = base + f.xy / weight;
    // A grab may occupy only the top left of a larger backing image.
    if (pc.extent.x != 0u) {
        vec2 size = vec2(textureSize(SOURCE(pc.grab, pc.grabSampler), 0));
        vec2 extent = min(vec2(pc.extent), size);
        g = clamp(g * extent, vec2(0.5), extent - 0.5) / size;
    }
    vec4 c = textureLod(SOURCE(pc.grab, pc.grabSampler), g, 0.0);
    if ((pc.swizzle & 256u) != 0u) {
        // The guest re-encodes a grab sampled through an sRGB view before blending into UNORM.
        c.rgb = mix(12.92 * c.rgb, 1.055 * pow(max(c.rgb, vec3(0.0)), vec3(1.0 / 2.4)) - 0.055,
                    greaterThan(c.rgb, vec3(0.0031308)));
    }
    color = vec4(vec3(c[pc.swizzle & 3u], c[(pc.swizzle >> 2) & 3u], c[(pc.swizzle >> 4) & 3u]) * f.a, f.a);
#endif
}
)";
} // namespace

thread_local Renderer::Impl::FxRun Renderer::Impl::fx_run;

bool Renderer::Impl::FxRun::Matches(const FxRun& other) const {
    if (!resolve || !other.resolve) return resolve == other.resolve;
    return count == other.count && !std::memcmp(&rect, &other.rect, sizeof(rect)) && !std::memcmp(&pc, &other.pc, sizeof(pc)) &&
           !std::memcmp(mask, other.mask, count * sizeof(*mask)) && !std::memcmp(eq, other.eq, count * sizeof(*eq));
}

bool Renderer::Impl::PrepareFx(FxRun& run, const FxGrab& grab, const CpuRead& cpu, ShaderRef& ps, u32 w, u32 h, u32 count, const VkImageView* views, VkRect2D sc, const Target* depth) {
    if (caps.path != ShaderPath::Objects || !HasClearRectVs() || !count || count > 2 || (prep.distortion && count != 1) || !sc.extent.width || !sc.extent.height ||
        (depth && (depth->display || !(depth->t.usage & VK_IMAGE_USAGE_TRANSFER_SRC_BIT))) ||
        prep.in.frag_scale || prep.in.object_motion || !ps_const_patches.empty() || !stores.empty()) return false;
    for (u32 i = 0; i < count; ++i) {
        const auto& e = blend_memo.eq[i];
        const bool over = e.dstColorBlendFactor == VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA && e.colorBlendOp == VK_BLEND_OP_ADD;
        const bool add = e.dstColorBlendFactor == VK_BLEND_FACTOR_ONE &&
                         (e.colorBlendOp == VK_BLEND_OP_ADD || e.colorBlendOp == VK_BLEND_OP_REVERSE_SUBTRACT);
        if (!views[i] || !blend_memo.blend[i] || !blend_memo.mask[i] || (blend_memo.mask[i] & 8) || prep.in.mrt_class[i] ||
            e.srcColorBlendFactor != VK_BLEND_FACTOR_SRC_ALPHA || !(over || (add && !prep.distortion)) ||
            (ctx[0x31D + 15 * i] & 0x1F) == 8) return false;
        run.mask[i] = blend_memo.mask[i];
        run.eq[i] = {VK_BLEND_FACTOR_ONE, e.dstColorBlendFactor, e.colorBlendOp, VK_BLEND_FACTOR_ZERO, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD};
    }

    run.rect = sc;
    run.scissor_pixels = sc.extent.width * sc.extent.height;
    run.count = count;
    auto& pc = run.pc;
    // Round the scissor outwards. Clamp the bilinear footprint to texels cleared by this pass.
    const int x = sc.offset.x / 2, y = sc.offset.y / 2;
    const u32 end_x = (sc.offset.x + sc.extent.width + 1) / 2, end_y = (sc.offset.y + sc.extent.height + 1) / 2;
    run.half_rect = {{x, y}, {end_x - x, end_y - y}};
    pc.bounds[0] = float(x) + 0.5f;
    pc.bounds[1] = float(y) + 0.5f;
    pc.bounds[2] = float(end_x) - 0.5f;
    pc.bounds[3] = float(end_y) - 0.5f;
    if (depth && (end_x * 2 > depth->w || end_y * 2 > depth->h)) return false;
    w = (w + 1) / 2, h = (h + 1) / 2;
    if (prep.distortion) {
        // particleDistortion: T# in s4..11, sampler in s12..15, grab UV scale and origin in cb0[0..3].
        const auto& slots = *prep.slots;
        if (ps_table.size() < slots.size()) return false;
        const u32* texture = nullptr;
        const u32* elements = ps_table.data() + ps_table.size() - slots.size();
        for (size_t i = 0; i < slots.size(); ++i) {
            if (slots[i].path.depth || !prep.desc[i]) continue;
            const auto& spec = prep.spec[i];
            if (slots[i].path.reg == 4 && slots[i].kind == Gcn::SlotKind::Texture) {
                if (spec.dim != Gcn::Dim::D2 || spec.cls != Gcn::Class::Float) return false;
                if (spec.srgb) pc.map |= 256;
                pc.grab = elements[i];
                texture = prep.desc[i];
                if (spec.part) {
                    pc.width = (prep.desc[i][2] & 0x3fff) + 1;
                    pc.height = (prep.desc[i][2] >> 14 & 0x3fff) + 1;
                }
            }
            if (slots[i].path.reg == 12 && slots[i].kind == Gcn::SlotKind::Sampler) {
                if (spec.unnormalized) return false;
                if (!spec.degamma) pc.map |= 256;
                pc.sampler = elements[i];
            }
        }
        if (!pc.grab || !pc.sampler) return false;
        pc.map |= prep.in.mrt_map[0];
        const u64 table = u64(sh[0x0E]) | (u64(sh[0x0F] & 0xffff) << 32);
        const auto* vb = table ? static_cast<const u32*>(cpu(table + 0x60, 16)) : nullptr;
        const u64 cb = vb ? u64(vb[0]) | (u64(vb[1] & 0xffff) << 32) : 0;
        const void* scale = cb ? cpu(cb, sizeof(pc.transform)) : nullptr;
        if (!scale) return false;
        std::memcpy(pc.transform, scale, sizeof(pc.transform));
        // A grab estimates screen coverage, not overdraw. Small grabs avoid both passes.
        if (grab.Matches(ctx[0x318], texture[0]) && !(texture[1] & 0x3f) &&
            u64(grab.x) + grab.w <= w * 2 && u64(grab.y) + grab.h <= h * 2) {
            if (u64(grab.w) * grab.h <= u64(w) * h) return false;
            // Only narrow the resolve for a 1:1 scene-to-grab transform. Leave the producer and depth
            // on the original scissor so different grabs can reuse depth. Allow a border for filtering.
            const float tw = float((texture[2] & 0x3fff) + 1), th = float((texture[2] >> 14 & 0x3fff) + 1);
            const auto t = std::bit_cast<std::array<float, 4>>(pc.transform);
            if (u64(grab.dx) + grab.w <= u32(tw) && u64(grab.dy) + grab.h <= u32(th) &&
                std::abs(t[0] * tw - 1.f) < 0.0001f && std::abs(t[1] * th + 1.f) < 0.0001f &&
                std::abs(t[2] * tw + grab.x - grab.dx) <= 1.f && std::abs((1.f - t[3]) * th + grab.y - grab.dy) <= 1.f) {
                constexpr int border = 8;
                const int left = std::max(sc.offset.x, int(grab.x) - border), top = std::max(sc.offset.y, int(grab.y) - border);
                const int right = std::min(int(sc.offset.x + sc.extent.width), int(grab.x + grab.w) + border);
                const int bottom = std::min(int(sc.offset.y + sc.extent.height), int(grab.y + grab.h) + border);
                if (right > left && bottom > top) run.rect = {{left, top}, {u32(right - left), u32(bottom - top)}};
            }
        }
    }

    prep.in.half_fx = true;
    prep.in.frag_scale = std::bit_cast<u64>(std::array{2.f, 2.f});
    prep.key = TranslationKey(prep.pkey, prep.in, prep.spec);
    u64 unused = 0;
    const ShaderRef producer = Translated(Gcn::Stage::Pixel, draw_ps_addr, cpu, prep, unused);
    if (!producer) return false;

    std::scoped_lock lock(res_lock);
    VkShaderEXT& resolve = fx_resolve[count - 1];
    if (!resolve) {
        std::string error;
        const auto words = compiler.Spirv(kFxResolve, shaderc_fragment_shader, error, {{"TWO_TARGETS", count == 2 ? "1" : "0"}});
        if (words.empty() || !(resolve = Create(words, VK_SHADER_STAGE_FRAGMENT_BIT, 0))) return false;
    }
    if (!fx_linear) {
        VkSamplerCreateInfo ci{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        ci.magFilter = ci.minFilter = VK_FILTER_LINEAR;
        ci.addressModeU = ci.addressModeV = ci.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vkCreateSampler(dev, &ci, nullptr, &fx_linear) != VK_SUCCESS) return false;
    }
    if (!fx_sampler && !(fx_sampler = Bindless(kSamplerBinding, VK_NULL_HANDLE, fx_linear))) return false;
    pc.linear = fx_sampler;
    if (depth) {
        auto& z = fx_depths[u64(w) | (u64(h) << 16) | (u64(depth->fmt) << 32)];
        if (!z.img) {
            VkFormatProperties props{};
            vkGetPhysicalDeviceFormatProperties(pd, depth->fmt, &props);
            constexpr auto blit = VK_FORMAT_FEATURE_BLIT_SRC_BIT | VK_FORMAT_FEATURE_BLIT_DST_BIT;
            if ((props.optimalTilingFeatures & blit) != blit) return false;
            z = MakeImage(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, depth->fmt, w, h, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                          VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                          VK_IMAGE_ASPECT_DEPTH_BIT, 1, 0, true);
            if (!z.img) return false;
        }
        run.depth = z.img;
        run.depth_view = z.view;
    }
    for (u32 i = 0; i < count; ++i) {
        auto& f = fx_fields[u64(w) | u64(h) << 32 | u64(i) << 63];
        if (!f.image.img) {
            f.image = MakeImage(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R16G16B16A16_SFLOAT, w, h, 1, 1,
                                VK_SAMPLE_COUNT_1_BIT, VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
                                VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, true);
            if (!f.image.img) return false;
        }
        if (!f.element && !(f.element = Bindless(0, f.image.view, VK_NULL_HANDLE))) return false;
        pc.layers[i] = f.element;
        run.field[i] = f.image.img;
        run.view[i] = f.image.view;
    }
    if (prep.distortion) ps_table.insert(ps_table.end(), pc.transform, pc.transform + 4);
    ps = producer;
    run.resolve = resolve;
    return true;
}

void Renderer::Impl::ReduceFxDepth(const FxRun& run, const Target& depth) {
    if (fx_depth.source == depth.t.img && fx_depth.reduced == run.depth &&
        !std::memcmp(&fx_depth.area, &run.half_rect, sizeof(run.half_rect))) return;
    fx_depth = {depth.t.img, run.depth, run.half_rect};
    const u32 pair = prof >= Gow3::LiveGpuProf::kFxNative ? ProfBegin({.a = 1, .kind = Gow3::LiveGpuProf::kFx}) : ~0u;
    constexpr auto tests = VK_PIPELINE_STAGE_2_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_2_LATE_FRAGMENT_TESTS_BIT;
    constexpr auto transfer = VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT;
    // The original depth stays untouched. Reuse one scratch attachment across compatible particle draws.
    const VkImageAspectFlags aspects = VK_IMAGE_ASPECT_DEPTH_BIT | (depth.stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    const VkImageMemoryBarrier2 discard{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr, tests | transfer,
        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, transfer, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
        VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED, run.depth, {aspects, 0, 1, 0, 1}};
    const VkMemoryBarrier2 ready{VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, tests | transfer,
        VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT, transfer, VK_ACCESS_2_TRANSFER_READ_BIT};
    const VkDependencyInfo dep{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 1, &ready, 0, nullptr, 1, &discard};
    vkCmdPipelineBarrier2(cmd, &dep);
    const auto [x, y] = run.half_rect.offset;
    const int ex = x + int(run.half_rect.extent.width), ey = y + int(run.half_rect.extent.height);
    constexpr VkImageSubresourceLayers layer{VK_IMAGE_ASPECT_DEPTH_BIT, 0, 0, 1};
    const VkImageBlit blit{layer, {{2 * x, 2 * y, 0}, {2 * ex, 2 * ey, 1}}, layer, {{x, y, 0}, {ex, ey, 1}}};
    vkCmdBlitImage(cmd, depth.t.img, VK_IMAGE_LAYOUT_GENERAL, run.depth, VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_NEAREST);
    StageBarrier(cmd, transfer, VK_ACCESS_2_TRANSFER_WRITE_BIT, tests,
                 VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_2_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT);
    ProfEnd(pair);
}

void Renderer::Impl::ResolveFx() {
    const FxRun& r = fx_run;
    const u32 pair = prof >= Gow3::LiveGpuProf::kFxNative ?
        ProfBegin({.b = r.scissor_pixels, .n = r.rect.extent.width,
                   .m = r.rect.extent.height, .kind = Gow3::LiveGpuProf::kFx, .samples = u8(r.depth != VK_NULL_HANDLE)}) : ~0u;
    StageBarrier(cmd, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT, VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                 VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT, VK_ACCESS_2_SHADER_SAMPLED_READ_BIT);
    VkRenderingAttachmentInfo colors[2]{};
    for (u32 i = 0; i < r.count; ++i) {
        auto& a = colors[i];
        a.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        a.imageView = bound_color[i];
        a.imageLayout = VK_IMAGE_LAYOUT_GENERAL;
        a.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    }
    VkRenderingInfo info{VK_STRUCTURE_TYPE_RENDERING_INFO};
    info.renderArea = r.rect;
    info.layerCount = 1;
    info.colorAttachmentCount = r.count;
    info.pColorAttachments = colors;
    vkCmdBeginRendering(cmd, &info);
    const VkShaderStageFlagBits stages[]{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_GEOMETRY_BIT, VK_SHADER_STAGE_FRAGMENT_BIT};
    const VkShaderEXT shaders[]{clear_rect_ref.obj, VK_NULL_HANDLE, r.resolve};
    BindShaders(cmd, 3, stages, shaders);
    static_assert(sizeof(r.pc) == 64);
    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, sizeof(r.pc), &r.pc);
    const VkViewport vp{float(r.rect.offset.x), float(r.rect.offset.y), float(r.rect.extent.width), float(r.rect.extent.height), 0, 1};
    vkCmdSetViewportWithCount(cmd, 1, &vp);
    vkCmdSetScissorWithCount(cmd, 1, &r.rect);
    vkCmdSetPrimitiveTopology(cmd, VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP);
    vkCmdSetPrimitiveRestartEnable(cmd, VK_FALSE);
    vkCmdSetCullMode(cmd, VK_CULL_MODE_NONE);
    vkCmdSetDepthTestEnable(cmd, VK_FALSE);
    vkCmdSetDepthWriteEnable(cmd, VK_FALSE);
    vkCmdSetDepthBiasEnable(cmd, VK_FALSE);
    vkCmdSetStencilTestEnable(cmd, VK_FALSE);
    if (caps.depth_bounds) vkCmdSetDepthBoundsTestEnable(cmd, VK_FALSE);
    SetBlendEquation(cmd, 0, r.count, r.eq);
    SetWriteMask(cmd, 0, r.count, r.mask);
#ifdef GOW3_OFFLINE
    if (fx_ablate != "resolve")
#endif
        vkCmdDraw(cmd, 4, 1, 0, 0);
    vkCmdEndRendering(cmd);
    ProfEnd(pair);
    fx_run.resolve = VK_NULL_HANDLE;
    dyn = {};
}

void Renderer::Impl::DestroyFx() {
    for (auto& [_, f] : fx_fields)
        if (f.image.img) FreeImage(f.image);
    for (auto& [_, z] : fx_depths)
        if (z.img) FreeImage(z);
    for (auto s : fx_resolve)
        if (s) DestroyShader(dev, s, nullptr);
    if (fx_linear) vkDestroySampler(dev, fx_linear, nullptr);
}
} // namespace Gpu
