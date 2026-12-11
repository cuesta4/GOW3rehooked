// SPDX-License-Identifier: MIT
// Shaders for the Vulkan backend (ffx_vk.cpp), replacing the SDK's thousands of pre-built permutations: each FSR 3.1.4
// upscaler pass is compiled at build time from the SDK's GLSL with the options ffx_api_fsr3.cpp accepts, in 16-bit
// math where the SDK has that variant (src/externals/CMakeLists.txt), and its bindings are read from the SPIR-V here.
#include <array>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include <FidelityFX/host/ffx_fsr3upscaler.h>
#include "ffx_shader_blobs.h"
#include "src/components/fsr3upscaler/ffx_fsr3upscaler_private.h"

namespace {
#include "fsr3_shaders.inc"  // kShaders[FFX_FSR3UPSCALER_PASS_GENERATE_REACTIVE + 1][2]: SPIR-V per pass, {32-bit, 16-bit}

// The resources of a pass as ffx_vk.cpp reads them from FfxShaderBlob: constant buffers, sampled and storage images.
struct Bindings {
    std::vector<std::string> names;
    std::vector<const char*> name_ptrs;
    std::vector<uint32_t> slots, counts, spaces;
};
struct Reflected {
    std::span<const uint32_t> code;
    Bindings kind[3];  // CB, SRV texture, UAV texture
};

void Reflect(std::span<const uint32_t> code, Reflected& r) {
    enum : uint32_t { OpName = 5, OpTypeImage = 25, OpTypeArray = 28, OpTypePointer = 32, OpConstant = 43, OpFunctionCall = 57,
                      OpVariable = 59, OpImageTexelPointer = 60, OpLoad = 61, OpAccessChain = 65, OpInBoundsAccessChain = 66,
                      OpDecorate = 71 };
    struct Var { uint32_t type, storage; };
    std::unordered_map<uint32_t, std::string> names;
    std::unordered_map<uint32_t, uint32_t> set, binding, pointee, constants, image_sampled;
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> arrays;  // element type, length id
    std::vector<std::pair<uint32_t, Var>> vars;
    std::unordered_set<uint32_t> used;  // like the SDK's reflection, only resources the code accesses (glslc keeps the rest)
    for (size_t i = 5; i < code.size();) {
        const uint32_t op = code[i] & 0xffff, n = code[i] >> 16;
        const uint32_t* w = &code[i];
        if (op == OpLoad || op == OpAccessChain || op == OpInBoundsAccessChain || op == OpImageTexelPointer) used.insert(w[3]);
        else if (op == OpFunctionCall) used.insert(w + 4, w + n);
        else if (op == OpName) names[w[1]] = reinterpret_cast<const char*>(w + 2);
        else if (op == OpDecorate && w[2] == 34) set[w[1]] = w[3];      // DescriptorSet
        else if (op == OpDecorate && w[2] == 33) binding[w[1]] = w[3];  // Binding
        else if (op == OpTypeImage) image_sampled[w[1]] = w[7];         // 1: sampled, 2: storage
        else if (op == OpTypeArray) arrays[w[1]] = {w[2], w[3]};
        else if (op == OpConstant) constants[w[2]] = w[3];
        else if (op == OpTypePointer) pointee[w[1]] = w[3];
        else if (op == OpVariable) vars.push_back({w[2], {w[1], w[3]}});
        i += n ? n : 1;
    }
    r.code = code;
    for (const auto& [id, var] : vars) {
        if (!binding.contains(id) || !used.contains(id)) continue;
        uint32_t type = pointee[var.type], count = 1;
        if (const auto a = arrays.find(type); a != arrays.end()) type = a->second.first, count = constants[a->second.second];
        int kind = -1;
        if (var.storage == 2) kind = 0;  // Uniform: a constant buffer block
        else if (const auto img = image_sampled.find(type); img != image_sampled.end()) kind = img->second == 1 ? 1 : 2;
        if (kind < 0) continue;  // samplers: ffx_vk.cpp binds its own at 1000+
        auto& b = r.kind[kind];
        b.names.push_back(names[id]);
        b.slots.push_back(binding[id]), b.counts.push_back(count), b.spaces.push_back(set[id]);
    }
    for (auto& b : r.kind)
        for (const auto& name : b.names) b.name_ptrs.push_back(name.c_str());  // r stays in place: the strings do not move
}

Reflected& Pass(uint32_t pass, bool fp16) {
    static std::array<std::array<Reflected, 2>, std::size(kShaders)> all;
    [[maybe_unused]] static const bool ready = [] {
        for (size_t p = 0; p < all.size(); ++p)
            for (int h = 0; h < 2; ++h) Reflect(kShaders[p][h], all[p][h]);
        return true;
    }();
    return all[pass][fp16];
}
} // namespace

FfxErrorCode ffxGetPermutationBlobByIndex(FfxEffect effectId, FfxPass passId, FfxBindStage, uint32_t permutationOptions, FfxShaderBlob* outBlob) {
    if (effectId != FFX_EFFECT_FSR3UPSCALER || passId >= std::size(kShaders)) return FFX_ERROR_INVALID_ARGUMENT;
    // The Lanczos lookup table only changes the reprojection filter's speed; the build uses the computed filter.
    auto& r = Pass(passId, permutationOptions & FSR3UPSCALER_SHADER_PERMUTATION_ALLOW_FP16);
    auto& [cb, srv, uav] = r.kind;
    const FfxShaderBlob blob{reinterpret_cast<const uint8_t*>(r.code.data()), uint32_t(r.code.size_bytes()),
                             uint32_t(cb.slots.size()), uint32_t(srv.slots.size()), uint32_t(uav.slots.size()), 0, 0, 0, 0,
                             cb.name_ptrs.data(), cb.slots.data(), cb.counts.data(), cb.spaces.data(),
                             srv.name_ptrs.data(), srv.slots.data(), srv.counts.data(), srv.spaces.data(),
                             uav.name_ptrs.data(), uav.slots.data(), uav.counts.data(), uav.spaces.data()};
    std::memcpy(outBlob, &blob, sizeof blob);  // FfxShaderBlob has const members
    return FFX_OK;
}

FfxErrorCode ffxIsWave64(FfxEffect, uint32_t, bool& isWave64) {
    isWave64 = false;  // no wave64 variants are built
    return FFX_OK;
}
