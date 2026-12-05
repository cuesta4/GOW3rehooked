// SPDX-License-Identifier: GPL-2.0-or-later
// The pass after the scene's resolve (kSceneResolveOrbHash): the resolved scene before transparents, particles, post and HUD.
#include "gpu/renderer_impl.h"
#include "main/host.h"
#include <algorithm>
#include <format>

namespace Gpu {

const Renderer::Impl::Target* Renderer::Impl::SampledDepth(size_t from, const Target& scene) {
    std::scoped_lock lock(targets_lock);
    for (const auto& [key, t] : targets)
        if (t.depth && t.w == scene.w && t.h == scene.h &&
            std::any_of(draw_rts.begin() + std::min(from, draw_rts.size()), draw_rts.end(), [&](const auto& u) { return u.first == t.t.img; }))
            return &t;
    return nullptr;
}

void Renderer::Impl::SceneResolved(const Target& scene, const Target* depth) {
    if (!scene_resolve_logged.exchange(true, std::memory_order_relaxed))
        Gow3::Log(std::format("Renderer: scene resolve into {:#x} ({}x{}, format {}), depth {}", scene.base, scene.w, scene.h, int(scene.fmt),
                              depth ? std::format("{:#x} ({} samples)", depth->base, depth->samples) : "not found"));
}

} // namespace Gpu
