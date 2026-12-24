// SPDX-License-Identifier: GPL-2.0-or-later
// Temporal AA (NVIDIA DLAA/DLSS or AMD FSR) on the scene: its resolve (SceneResolved in
// smaa.cpp) records the inputs, and the evaluation runs at the first later draw that samples the scene
// -- the post chain -- so the transparents and particles drawn in between are in the input and neither
// post nor HUD enters the temporal history. DLAA rotates the scene and output images after recording.
// Super resolution writes the display target directly (BeginDisplayRedirect).
//
// NGX is loaded dynamically from the installed NVIDIA driver (the NGX core) and talks to the DLSS
// feature library the core finds through the search paths given at initialization ($GOW3_DLSS_DIR,
// _rehooked_/dlls where releases ship nvngx_dlss.dll or libnvidia-ngx-dlss.so, then the executable's
// or AppImage's directory).
// The Vulkan NGX ABI used here (entry points, parameter names and the parameter vtable slots) is the
// documented SDK surface; it follows LanternEngine's vk_dlss.cpp (GPL-2.0-or-later). Any failure --
// a non-NVIDIA device, a missing core or DLSS library, a refused feature -- logs once and leaves the
// mode off: the scene passes through untouched and no jitter is applied.
//
// Motion vectors are generated here at render resolution (dlaa/motion.comp) by reprojecting the
// resolved depth with the guest camera's current and previous view-projections (published per pass
// by the hook in patches/frame_hooks.cpp; gpu/dlaa_state.h), in pixels, current -> previous,
// excluding jitter. The game's VelocityPass overlays motion from its animated geometry using a second attachment with
// the vectors before the native blur's clamp and encoding. The main camera supplies the sample offset to NGX.
#include "gpu/renderer_impl.h"
#include "gpu/dlaa_state.h"
#include "main/host.h"
#include "patches/extras.h"
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <format>
#include <mutex>
#include <string>
#include <vector>
#ifdef _WIN32
#include <windows.h>
#pragma comment(lib, "advapi32.lib")
#else
#include <dlfcn.h>
#endif

namespace Gpu {
namespace {
// ---- NGX Vulkan ABI (NVIDIA DLSS SDK, NGX API 1.5; values from the public SDK headers) ----
using NgxResult = unsigned int;
constexpr bool NgxFailed(NgxResult r) { return (r & 0xFFF00000u) == 0xBAD00000u; }
constexpr unsigned kNgxApiVersion = 0x15;
constexpr int kFeatureSuperSampling = 1;
constexpr unsigned long long kUnregisteredAppId = 231313132;  // NVIDIA's id for apps without a project id
constexpr int kPerfQualityDlaa = 5;
constexpr int kFlagMvLowRes = 1 << 1;  // motion vectors at render (input) resolution; LDR input (no HDR/exposure flags)

struct NgxParameter;
struct NgxHandle;
struct NgxPathList {
    const wchar_t* const* path;
    unsigned int length;
};
using NgxLogCallback = void (*)(const char* message, int level, int feature);
struct NgxLogging {
    NgxLogCallback callback;
    int minimum_level;  // 0 off, 1 on, 2 verbose
    bool disable_other_sinks;
};
struct NgxFeatureCommon {
    NgxPathList path_list;
    void* internal_data;
    NgxLogging logging;
};
struct NgxImageViewInfo {
    VkImageView image_view;
    VkImage image;
    VkImageSubresourceRange subresource_range;
    VkFormat format;
    unsigned int width;
    unsigned int height;
};
struct NgxResource {
    union {
        NgxImageViewInfo image_view_info;
        struct {
            VkBuffer buffer;
            unsigned int size_in_bytes;
        } buffer_info;
    } resource;
    int type;  // 0 image view, 1 buffer
    bool read_write;
};
using NgxInitFn = NgxResult (*)(unsigned long long app_id, const wchar_t* data_path, VkInstance, VkPhysicalDevice, VkDevice,
                                PFN_vkGetInstanceProcAddr, PFN_vkGetDeviceProcAddr, unsigned version, const NgxFeatureCommon*);
using NgxGetParamsFn = NgxResult (*)(NgxParameter**);
using NgxDestroyParamsFn = NgxResult (*)(NgxParameter*);
using NgxCreateFn = NgxResult (*)(VkDevice, VkCommandBuffer, int feature, NgxParameter*, NgxHandle**);
using NgxEvaluateFn = NgxResult (*)(VkCommandBuffer, const NgxHandle*, const NgxParameter*, void* progress_callback);
using NgxReleaseFn = NgxResult (*)(NgxHandle*);
// The core's export, unlike the SDK header's wrapper, also writes a 32-bit value through its second argument.
using NgxShutdownFn = NgxResult (*)(VkDevice, std::uint32_t*);

// NVSDK_NGX_Parameter's Set/Get overloads reached through its vtable. The slot order differs between
// the MSVC-laid-out Windows core and the Itanium-layout Linux core; this build may use either ABI
// itself, so the slots are fixed per target platform (verified at init by a set/get probe).
#ifdef _WIN32
enum NgxSlot { kSetVoid = 0, kSetInt = 3, kSetUint = 4, kSetFloat = 6, kGetVoid = 8, kGetInt = 11, kGetUint = 12, kGetFloat = 14 };
#else
enum NgxSlot { kSetFloat = 1, kSetUint = 3, kSetInt = 4, kSetVoid = 7, kGetFloat = 9, kGetUint = 11, kGetInt = 12, kGetVoid = 15 };
#endif
template <class Fn> Fn NgxSlotFn(NgxParameter* p, int slot) {
    return reinterpret_cast<Fn>((*reinterpret_cast<void***>(p))[slot]);
}
void NgxSetI(NgxParameter* p, const char* name, int v) { NgxSlotFn<void (*)(NgxParameter*, const char*, int)>(p, kSetInt)(p, name, v); }
void NgxSetUI(NgxParameter* p, const char* name, unsigned v) { NgxSlotFn<void (*)(NgxParameter*, const char*, unsigned)>(p, kSetUint)(p, name, v); }
void NgxSetF(NgxParameter* p, const char* name, float v) { NgxSlotFn<void (*)(NgxParameter*, const char*, float)>(p, kSetFloat)(p, name, v); }
void NgxSetP(NgxParameter* p, const char* name, void* v) { NgxSlotFn<void (*)(NgxParameter*, const char*, void*)>(p, kSetVoid)(p, name, v); }
NgxResult NgxGetI(NgxParameter* p, const char* name, int* v) { return NgxSlotFn<NgxResult (*)(NgxParameter*, const char*, int*)>(p, kGetInt)(p, name, v); }
NgxResult NgxGetUI(NgxParameter* p, const char* name, unsigned* v) { return NgxSlotFn<NgxResult (*)(NgxParameter*, const char*, unsigned*)>(p, kGetUint)(p, name, v); }
NgxResult NgxGetF(NgxParameter* p, const char* name, float* v) { return NgxSlotFn<NgxResult (*)(NgxParameter*, const char*, float*)>(p, kGetFloat)(p, name, v); }
NgxResult NgxGetP(NgxParameter* p, const char* name, void** v) { return NgxSlotFn<NgxResult (*)(NgxParameter*, const char*, void**)>(p, kGetVoid)(p, name, v); }
const char* PerfQualityName(int q) {  // NVSDK_NGX_PerfQuality_Value, for logs
    switch (q) {
        case 0: return "Performance";
        case 1: return "Balanced";
        case 2: return "Quality";
        case 3: return "UltraPerformance";
        case 4: return "UltraQuality";
        default: return "DLAA";
    }
}

void NgxLog(const char* message, int level, int) {
    Gow3::Log(std::format("DLAA NGX (level {}): {}", level, message ? message : ""));
}

struct NgxState {
#ifdef _WIN32
    HMODULE core = nullptr;
#else
    void* core = nullptr;
#endif
    NgxInitFn init = nullptr;
    NgxGetParamsFn get_capability_parameters = nullptr, allocate_parameters = nullptr;
    NgxDestroyParamsFn destroy_parameters = nullptr;
    NgxCreateFn create_feature = nullptr;
    NgxEvaluateFn evaluate_feature = nullptr;
    NgxReleaseFn release_feature = nullptr;
    NgxShutdownFn shutdown = nullptr;
    bool initialized = false;
    NgxParameter* capabilities = nullptr;
    NgxParameter* params = nullptr;
    NgxHandle* feature = nullptr;
    std::string problem;  // last failure, logged once per distinct text

    void Fail(std::string why) {
        if (problem != why) Gow3::Log("DLAA: " + why);
        problem = std::move(why);
    }
    template <class Fn> bool Load(Fn& fn, const char* name) {
#ifdef _WIN32
        fn = reinterpret_cast<Fn>(GetProcAddress(core, name));
#else
        fn = reinterpret_cast<Fn>(dlsym(core, name));
#endif
        return fn != nullptr;
    }
    bool LoadCore() {
#ifdef _WIN32
        // The driver records its NGX core under this key (the SDK's loader does the same).
        wchar_t dir[MAX_PATH];
        DWORD size = sizeof(dir);
        if (RegGetValueW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\NVIDIA Corporation\\Global\\NGXCore", L"FullPath", RRF_RT_REG_SZ, nullptr, dir, &size) == ERROR_SUCCESS)
            core = LoadLibraryW((std::wstring(dir) + L"\\_nvngx.dll").c_str());
        if (!core) {  // some laptop installs leave the key out: the newest DriverStore copy in use
            wchar_t windows[MAX_PATH];
            const UINT length = GetSystemDirectoryW(windows, MAX_PATH);
            if (length > 0 && length < MAX_PATH) {
                const std::wstring repo = std::wstring(windows) + L"\\DriverStore\\FileRepository\\";
                WIN32_FIND_DATAW found;
                std::wstring newest;
                FILETIME newest_time{};
                if (HANDLE h = FindFirstFileW((repo + L"nv*").c_str(), &found); h != INVALID_HANDLE_VALUE) {
                    do {
                        if (!(found.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)) continue;
                        const std::wstring file = repo + found.cFileName + L"\\_nvngx.dll";
                        WIN32_FILE_ATTRIBUTE_DATA info;
                        if (GetFileAttributesExW(file.c_str(), GetFileExInfoStandard, &info) && CompareFileTime(&info.ftLastWriteTime, &newest_time) > 0)
                            newest = file, newest_time = info.ftLastWriteTime;
                    } while (FindNextFileW(h, &found));
                    FindClose(h);
                }
                if (!newest.empty()) core = LoadLibraryW(newest.c_str());
            }
        }
#else
        core = dlopen("libnvidia-ngx.so.1", RTLD_NOW);
        if (!core) core = dlopen("libnvidia-ngx.so", RTLD_NOW);
#endif
        if (!core) {
            Fail("the NVIDIA NGX core was not found (an NVIDIA driver with DLSS support is needed); DLAA is off");
            return false;
        }
        if (!Load(init, "NVSDK_NGX_VULKAN_Init_Ext2") || !Load(get_capability_parameters, "NVSDK_NGX_VULKAN_GetCapabilityParameters") ||
            !Load(allocate_parameters, "NVSDK_NGX_VULKAN_AllocateParameters") || !Load(destroy_parameters, "NVSDK_NGX_VULKAN_DestroyParameters") ||
            !Load(create_feature, "NVSDK_NGX_VULKAN_CreateFeature1") || !Load(evaluate_feature, "NVSDK_NGX_VULKAN_EvaluateFeature") ||
            !Load(release_feature, "NVSDK_NGX_VULKAN_ReleaseFeature") || !Load(shutdown, "NVSDK_NGX_VULKAN_Shutdown1")) {
            Fail("the NVIDIA NGX core lacks the Vulkan entry points; DLAA is off");
            return false;
        }
        return true;
    }
    // Values set through the vtable must read back unchanged, or the slot layout is not the expected one.
    bool ParameterAbiOk() {
        NgxSetI(capabilities, "gow3.Probe.I", 0x5A5A);
        NgxSetUI(capabilities, "gow3.Probe.UI", 77u);
        NgxSetF(capabilities, "gow3.Probe.F", 1.25f);
        void* probe_p = reinterpret_cast<void*>(static_cast<size_t>(0x5A5A));
        NgxSetP(capabilities, "gow3.Probe.P", probe_p);
        int i = 0;
        unsigned ui = 0;
        float f = 0.0f;
        void* p = nullptr;
        return !NgxFailed(NgxGetI(capabilities, "gow3.Probe.I", &i)) && i == 0x5A5A && !NgxFailed(NgxGetUI(capabilities, "gow3.Probe.UI", &ui)) && ui == 77u &&
               !NgxFailed(NgxGetF(capabilities, "gow3.Probe.F", &f)) && f == 1.25f &&
               !NgxFailed(NgxGetP(capabilities, "gow3.Probe.P", &p)) && p == probe_p;
    }
    void Close(VkDevice dev) {
        if (feature && release_feature) release_feature(feature);
        feature = nullptr;
        if (params && destroy_parameters) destroy_parameters(params);
        params = nullptr;
        if (capabilities && destroy_parameters) destroy_parameters(capabilities);
        capabilities = nullptr;
        if (std::uint32_t out = 0; initialized && shutdown && dev) shutdown(dev, &out);
        initialized = false;
#ifdef _WIN32
        if (core) FreeLibrary(core);
#else
        if (core) dlclose(core);
#endif
        core = nullptr;
    }
};

NgxResource NgxImageResource(VkImageView view, VkImage image, VkImageAspectFlags aspect, VkFormat format, u32 w, u32 h, bool rw) {
    NgxResource r{};
    r.resource.image_view_info = {view, image, {aspect, 0, 1, 0, 1}, format, w, h};
    r.type = 0;
    r.read_write = rw;
    return r;
}

// Transform current clip space directly to previous clip space. Compose in double precision once
// per frame instead of undoing and reapplying the view-projection in every pixel.
bool Reproject(const float cur[16], const float prev[16], float transform[16]) {
    double a[4][8]{};
    for (int r = 0; r < 4; ++r) {
        for (int c = 0; c < 4; ++c) a[r][c] = cur[c * 4 + r];
        a[r][4 + r] = 1.0;
    }
    for (int c = 0; c < 4; ++c) {
        int pivot = c;
        for (int r = c + 1; r < 4; ++r)
            if (std::fabs(a[r][c]) > std::fabs(a[pivot][c])) pivot = r;
        if (!std::isfinite(a[pivot][c]) || std::fabs(a[pivot][c]) < 1e-12) return false;
        if (pivot != c)
            for (int k = 0; k < 8; ++k) std::swap(a[c][k], a[pivot][k]);
        for (int r = 0; r < 4; ++r) {
            if (r == c) continue;
            const double f = a[r][c] / a[c][c];
            for (int k = c; k < 8; ++k) a[r][k] -= f * a[c][k];
        }
    }
    for (int r = 0; r < 4; ++r) {
        // The left half is diagonal after elimination. Normalize the inverse in the right half.
        for (int c = 4; c < 8; ++c) a[r][c] /= a[r][r];
    }
    for (int c = 0; c < 4; ++c) {
        for (int r = 0; r < 4; ++r) {
            double v = 0.0;
            for (int k = 0; k < 4; ++k) v += prev[k * 4 + r] * a[k][4 + c];
            transform[c * 4 + r] = float(v);
        }
    }
    return true;
}

bool MatricesNear(const float* a, const float* b) {
    for (int k = 0; k < 16; ++k)
        if (std::fabs(a[k] - b[k]) > 1e-5f) return false;
    return true;
}

struct DlaaPush {
    float reprojection[16];
    float size[2];
    float jit_ndc[2];
    float object_jitter[2];
    float z_remap;
    u32 flags;  // 1: object motion, 2: the bloom needs the overlay
};
static_assert(sizeof(DlaaPush) == 96);

struct BloomPush {
    float tonemap[8];
    u32 w, h, out_w, out_h;
};
} // namespace

void Renderer::SetTemporalAA(const Gow3::Config& config) {
    auto& aa = d->dlaa;
    const auto& out = Gow3::Resolutions[config.resolution];
    aa.out_w = out.width, aa.out_h = out.height;
    if (config.anti_aliasing == Gow3::AntiAliasing::Fsr) d->SetupFsr();
    else {
        if (!d->SetupNgx()) return;
        aa.perf_quality = Gow3::NgxPerfQuality(config);
    }
    aa.on = d->SetupMotion();
    d->sr_possible = aa.on && Gow3::Upscales(config);
}

void Renderer::SetDlaaCamera(const Gow3::DlaaCapture::Snapshot& camera) {
    if (!d->stats.replay) d->dlaa.camera = camera;
}

bool Renderer::Impl::SetupNgx() {
    if (dlaa.ngx) return dlaa.on;  // already attempted (success keeps `on`; failure stays off)
    auto* const ngx = new NgxState{};
    const auto fail = [&](const std::string& why) {
        ngx->Fail(why);
        ngx->Close(dev);
        if (dlaa.ngx == ngx) dlaa.ngx = nullptr;
        delete ngx;
        return false;
    };
    if (!ngx->LoadCore()) return fail(ngx->problem.empty() ? "the NVIDIA NGX core could not be loaded; DLAA is off" : ngx->problem);
    // Search paths for the DLSS feature library: $GOW3_DLSS_DIR, _rehooked_/dlls, then the executable's directory.
    std::error_code ec;
    std::vector<std::wstring> paths;
#ifdef _WIN32
    if (const char* env = std::getenv("GOW3_DLSS_DIR"); env && *env) paths.push_back(std::filesystem::path(env).wstring());
    paths.push_back(Gow3::DllDirectory().wstring());
    paths.push_back(Gow3::ExecutableDirectory().wstring());
    const std::wstring data_path = (std::filesystem::temp_directory_path(ec) / "gow3-ngx").wstring();
#else
    const auto wide = [](const std::string& utf8) {
        std::wstring out;
        for (size_t i = 0; i < utf8.size();) {
            const auto c = static_cast<unsigned char>(utf8[i]);
            char32_t cp = c;
            size_t n = 1;
            if (c >= 0xC0 && i + 1 < utf8.size()) cp = c & 0x1F, n = 2;
            else if (c >= 0xE0 && i + 2 < utf8.size()) cp = c & 0x0F, n = 3;
            else if (c >= 0xF0 && i + 3 < utf8.size()) cp = c & 0x07, n = 4;
            for (size_t k = 1; k < n; ++k) cp = cp << 6 | (static_cast<unsigned char>(utf8[i + k]) & 0x3F);
            out.push_back(static_cast<wchar_t>(cp));
            i += n;
        }
        return out;
    };
    if (const char* env = std::getenv("GOW3_DLSS_DIR"); env && *env) paths.push_back(wide(env));
    paths.push_back(wide(Gow3::DllDirectory().string()));
    if (const char* image = std::getenv("APPIMAGE"); image && *image) paths.push_back(wide(std::filesystem::path(image).parent_path().string()));
    paths.push_back(wide(Gow3::ExecutableDirectory().string()));
    const std::wstring data_path = wide((std::filesystem::temp_directory_path(ec) / "gow3-ngx").string());
#endif
    std::filesystem::create_directories(std::filesystem::path(data_path), ec);
    std::vector<const wchar_t*> path_ptrs;
    for (const auto& p : paths) path_ptrs.push_back(p.c_str());
    const NgxFeatureCommon info{{path_ptrs.data(), static_cast<unsigned>(path_ptrs.size())}, nullptr,
                                {&NgxLog, std::getenv("GOW3_DLSS_LOG") ? 2 : 1, false}};
    const NgxResult r = ngx->init(kUnregisteredAppId, data_path.c_str(), inst, pd, dev, vkGetInstanceProcAddr, vkGetDeviceProcAddr, kNgxApiVersion, &info);
    if (NgxFailed(r)) return fail(std::format("NGX initialization failed (0x{:08x}); DLAA is off", r));
    ngx->initialized = true;
    if (NgxFailed(ngx->get_capability_parameters(&ngx->capabilities)) || !ngx->capabilities)
        return fail("the NGX capability query failed; DLAA is off");
    if (!ngx->ParameterAbiOk())
        return fail("the NGX parameter interface does not match this build's ABI; DLAA is off");
    int needs_driver = 0, dlss_available = 0;
    NgxGetI(ngx->capabilities, "SuperSampling.NeedsUpdatedDriver", &needs_driver);
    if (NgxFailed(NgxGetI(ngx->capabilities, "SuperSampling.Available", &dlss_available)) || !dlss_available) {
        int init_result = 0;
        NgxGetI(ngx->capabilities, "SuperSampling.FeatureInitResult", &init_result);
        return fail(needs_driver ? "DLSS needs a newer NVIDIA driver; DLAA is off"
                                 : std::format("DLSS is unavailable: the DLSS library was not found in _rehooked_/dlls, next to the "
                                               "executable or in GOW3_DLSS_DIR (init result {:#x}); DLAA/DLSS is off",
                                               init_result));
    }
    if (NgxFailed(ngx->allocate_parameters(&ngx->params)) || !ngx->params)
        return fail("NGX parameter allocation failed; DLAA is off");
    dlaa.ngx = ngx;
    Gow3::Log("DLAA: NVIDIA NGX Super Resolution available; the DLAA feature engages at the first scene resolve");
    return true;
}

bool Renderer::Impl::SetupMotion() {
    const auto fail = [](const char* why) { Gow3::Log(why); return false; };
    // The motion pipeline (dlaa/motion.comp): sampled depth in, storage motion out, matrices by push constant.
    constexpr VkDescriptorType kSampled = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kStorage = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    const VkDescriptorSetLayoutBinding bindings[]{{0, kSampled, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {1, kStorage, 1, VK_SHADER_STAGE_COMPUTE_BIT},
                                                  {2, kSampled, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {3, kStorage, 1, VK_SHADER_STAGE_COMPUTE_BIT},
                                                  {4, kSampled, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {5, kStorage, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
    const VkDescriptorSetLayoutCreateInfo sci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr,
                                              VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, u32(std::size(bindings)), bindings};
    if (vkCreateDescriptorSetLayout(dev, &sci, nullptr, &dlaa.set) != VK_SUCCESS) return fail("Temporal AA disabled: motion descriptor layout failed");
    const VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(DlaaPush)};
    const VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dlaa.set, 1, &pc};
    if (vkCreatePipelineLayout(dev, &lci, nullptr, &dlaa.layout) != VK_SUCCESS) return fail("Temporal AA disabled: motion pipeline layout failed");
    constexpr u32 kMotionSpv[]{
#include "dlaa_motion_spv.inc"
    };
    constexpr u32 kOverlaySpv[]{
#include "overlay_motion_spv.inc"
    };
    constexpr u32 kReactiveSpv[]{
#include "fsr_motion_spv.inc"
    };
    constexpr u32 kBloomSpv[]{
#include "dlaa_bloom_spv.inc"
    };
    const auto make = [&](std::span<const u32> spv, VkPipeline& pipeline) {
        const VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, spv.size_bytes(), spv.data()};
        VkShaderModule mod = VK_NULL_HANDLE;
        if (vkCreateShaderModule(dev, &mi, nullptr, &mod) != VK_SUCCESS) return false;
        VkComputePipelineCreateInfo pci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main"};
        pci.layout = dlaa.layout;
        const VkResult created = vkCreateComputePipelines(dev, pipeline_cache, 1, &pci, nullptr, &pipeline);
        vkDestroyShaderModule(dev, mod, nullptr);
        return created == VK_SUCCESS;
    };
    if (!make(kMotionSpv, dlaa.motion)) return fail("Temporal AA disabled: motion pipeline creation failed");
    if (!make(dlaa.fsr ? std::span<const u32>(kReactiveSpv) : kOverlaySpv, dlaa.motion_overlay)) Gow3::Log("Temporal AA: overlay pipeline unavailable");
    if (!make(kBloomSpv, dlaa.bloom)) Gow3::Log("Temporal AA: bloom pipeline unavailable");
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    if (vkCreateSampler(dev, &si, nullptr, &dlaa.point) != VK_SUCCESS) return fail("Temporal AA disabled: sampler creation failed");
    return true;
}

void Renderer::Impl::DestroyDlaa() {
    Gow3::DlaaCapture::jitter_ready.store(false, std::memory_order_relaxed);
    if (dlaa.fsr) DestroyFsr();
    if (dlaa.mv.img) FreeImage(dlaa.mv);
    for (auto* t : {&dlaa.overlay, &dlaa.reactive})
        if (t->img) FreeImage(*t), *t = {};
    dlaa.overlay_size = 0;
    if (dlaa.objects.t.img) FreeImage(dlaa.objects.t);
    for (Target* m : {&dlaa.output, &dlaa.mb_src, &dlaa.mb_out}) {
        for (auto v : m->owned_views) vkDestroyImageView(dev, v, nullptr);
        for (auto& [f, v] : m->attach)
            if (v && v != m->t.view) vkDestroyImageView(dev, v, nullptr);
        if (m->t.img) FreeImage(m->t);
        *m = {};
    }
    dlaa.mb_src_base = dlaa.mb_out_base = 0;
    vkDestroyImageView(dev, dlaa.depth_view, nullptr);
    vkDestroyPipeline(dev, dlaa.bloom, nullptr);
    vkDestroyPipeline(dev, dlaa.motion_overlay, nullptr);
    vkDestroyPipeline(dev, dlaa.motion, nullptr);
    vkDestroySampler(dev, dlaa.point, nullptr);
    vkDestroyPipelineLayout(dev, dlaa.layout, nullptr);
    vkDestroyDescriptorSetLayout(dev, dlaa.set, nullptr);
    if (auto* ngx = static_cast<NgxState*>(dlaa.ngx)) {
        ngx->Close(dev);
        delete ngx;
        dlaa.ngx = nullptr;
    }
    dlaa.on = false, dlaa.feature = false;
}

void Renderer::Impl::BeginDlaaFrame() {
    dlaa.velocity_base = 0, dlaa.walk_resolved = false, dlaa.resolved_base = 0;
    dlaa.bloom_pending = {};
    if (dlaa.mb_src_base || dlaa.mb_out_base) dlaa.mb_src_base = dlaa.mb_out_base = 0, RedirectChanged();
    if (dlaa.pending.scene) {  // no draw sampled the scene after its resolve: no post chain to anchor on
        dlaa.pending = {};
        if (!dlaa.logged_no_anchor) {
            dlaa.logged_no_anchor = true;
            Gow3::Log("Temporal AA skipped: the resolved scene was never sampled");
        }
    }
    if (stats.replay) return;
    // A submission without an evaluation (no scene resolve: a menu or screen the resolve list misses) would leave the
    // camera jittering with nothing to resolve it.
    if (!std::exchange(dlaa.evaluated, false)) Gow3::DlaaCapture::jitter_ready.store(false, std::memory_order_relaxed);
    const auto now = std::chrono::steady_clock::now();
    if (dlaa.last_begin.time_since_epoch().count()) {
        const double ms = std::chrono::duration<double, std::milli>(now - dlaa.last_begin).count();
        dlaa.frame_ms = float(std::clamp(ms, 1.0, 100.0));
    }
    dlaa.last_begin = now;
    if (!dlaa.camera.seq) dlaa.have_last = false;
}

bool Renderer::Impl::IsDlaaVelocityResolve(u64 shader) {
    return shader == 0x29966d1be34790b4ull || shader == 0xe26e97249596004cull;
}

u16 Renderer::Impl::DlaaMotionExport(Gcn::Stage stage, u64 shader) const {
    if (!dlaa.on || !dlaa.velocity_base || (u64(ctx[0x318]) << 8) != dlaa.velocity_base || stats.trace || stats.replay) return 0;
    // VelocityPass in R_FX.WAD. Each VS computes its signed delta into v5/v6 immediately before this instruction.
    if (stage == Gcn::Stage::Vertex) switch (shader) {
        case 0xd0b03eeba10c6e6bull: return 0x19d;
        case 0xa985b11e202405f7ull: case 0xebbf041540b15f88ull: return 0x1a0;
        case 0x3e2bd8e331e9cdf7ull: case 0x317bdf5d31e9cdf7ull: case 0xbcabf17831e9cdf7ull:
        case 0xd5294e7831e9cdf7ull: case 0x8233449831e9cdf7ull: case 0x426f4a6f31e9cdf7ull: return 0x1b1;
        case 0x51415aedfbdd4a71ull: case 0xd3342709fbdd4a71ull: case 0x13c8ec79fbdd4a71ull:
        case 0x51ba4f0ffbdd4a71ull: case 0xdff2db6afbdd4a71ull: case 0x12c7abfffbdd4a71ull: return 0x1b2;
        case 0x1f08886d834806eeull: case 0x1eb60177834806eeull: case 0xb9869329834806eeull: return 0x1ae;
    }
    if (stage == Gcn::Stage::Pixel) switch (shader) {
        case 0xd0b03eebc03ffde3ull: case 0xa985b11ecc59e40aull: case 0xebbf0415cc59e40aull:
        case 0x3e2bd8e369b01d95ull: case 0x51415aed69b01d95ull: case 0x317bdf5dbff45030ull: case 0xd3342709bff45030ull:
        case 0xbcabf178d8d8ad32ull: case 0x13c8ec79d8d8ad32ull: case 0xd5294e78f998dd83ull: case 0x51ba4f0ff998dd83ull:
        case 0x8233449894a76abfull: case 0xdff2db6a94a76abfull: case 0x426f4a6f48ae8d0dull: case 0x12c7abff48ae8d0dull:
        case 0x1f08886d446b6ac0ull: case 0x1eb601771948aa34ull: case 0xb9869329f34011ceull: return 1;
    }
    return 0;
}

void Renderer::Impl::BeginDlaaVelocityPass(const Target& velocity) {
    if (stats.trace || stats.replay || dlaa.velocity_base || velocity.samples != 1) return;
    Target& out = dlaa.objects;
    const bool fresh = !out.t.img || out.w != velocity.w || out.h != velocity.h;
    if (fresh) {
        if (out.t.img) graves.own.push_back(out.t);
        out = {};
        out.w = velocity.w, out.h = velocity.h, out.samples = 1;
        out.fmt = VK_FORMAT_R16G16B16A16_SFLOAT;
        out.t = MakeImage(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, out.fmt, out.w, out.h, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                          VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT,
                          VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, true);
        if (!out.t.img) return;
    }
    EndRendering();
    if (fresh) ToGeneral(cmd, out.t.img, VK_IMAGE_ASPECT_COLOR_BIT);
    const VkClearColorValue clear{};
    const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
    TempLabel(cmd, "Temporal AA object motion clear");
    vkCmdClearColorImage(cmd, out.t.img, VK_IMAGE_LAYOUT_GENERAL, &clear, 1, &range);
    TempLabelEnd(cmd);
    Barrier(cmd);
    dlaa.velocity_base = velocity.base;
}

bool Renderer::Impl::DlaaResolveDraw(const CpuRead& cpu) {
    if (!dlaa.on || stats.trace) return false;
    if (dlaa.walk_resolved) return true;  // up to the evaluation's anchor (Draw), which must run on the walk's thread
    if ((ctx[0x202] >> 4 & 7) != 1) return false;
    const u64 ps_addr = (u64)(sh[0x08] | (u64)sh[0x09] << 32) << 8;
    if (!ps_addr) return false;
    auto [it, fresh] = orb_hash_cache.try_emplace(ps_addr, 0);
    if (fresh) it->second = OrbShaderHash(ps_addr, cpu);
    if (IsSceneResolve(it->second)) return dlaa.walk_resolved = true, RedirectChanged(), true;
    return IsDlaaVelocityResolve(it->second);
}

void Renderer::Impl::DlaaUnknownVelocityDraw(u64 vs, u64 ps) {
    static std::mutex lock;
    static std::vector<std::pair<u64, u64>> seen;
    std::scoped_lock guard(lock);
    if (seen.size() >= 32 || std::find(seen.begin(), seen.end(), std::pair{vs, ps}) != seen.end()) return;
    seen.push_back({vs, ps});
    Gow3::Log(std::format("Temporal AA: VelocityPass draw with shaders outside the object-motion list (vs {:016x}, ps {:016x}); "
                          "its pixels keep the camera motion", vs, ps));
}

void Renderer::Impl::DlaaResolved(const Target& scene, const Target* hdr, const Target* bound, u64 db_base, bool gl_clip,
                                  const float* tonemap) {
    // The walk passed the resolve (serial recording: DlaaResolveDraw did not see it); the scene's flip buffer is read
    // as itself until its evaluation redirects it (Redirects).
    if (!dlaa.walk_resolved || dlaa.resolved_base != scene.base) dlaa.walk_resolved = true, dlaa.resolved_base = scene.base, RedirectChanged();
    if (stats.trace || stats.replay) return;  // diagnostics replay a frame as recorded; DLAA stays out of it
    if (scene.fmt != VK_FORMAT_R8G8B8A8_UNORM && scene.fmt != VK_FORMAT_R8G8B8A8_SRGB) return;
    const auto& camera = dlaa.camera;
    if (dlaa.have_last && dlaa.last_seq == camera.seq) return;
    // The camera jitters only while frames reach the evaluation below: a skipped frame would show it raw.
    Gow3::DlaaCapture::jitter_ready.store(false, std::memory_order_relaxed);
    if (!camera.seq) {
        if (!dlaa.logged_no_snap) {
            dlaa.logged_no_snap = true;
            Gow3::Log("Temporal AA skipped: no camera snapshot for this frame");
        }
        return;
    }
    // The resolved depth buffer: the resolve draw's own depth attachment when it is single-sampled
    // at the scene size, else the single-sampled depth target its DB registers name.
    const Target* z = bound && bound->depth && bound->samples == 1 && bound->w == scene.w && bound->h == scene.h ? bound : nullptr;
    if (!z && db_base) {
        std::scoped_lock lock(targets_lock);
        for (const auto& [key, t] : targets)
            if (t.base == db_base && t.depth && t.samples == 1 && t.w == scene.w && t.h == scene.h) z = &t;
    }
    if (!z) {
        if (!dlaa.logged_no_depth) {
            dlaa.logged_no_depth = true;
            Gow3::Log(std::format("Temporal AA skipped: no single-sampled scene depth (db {:#x})", db_base));
        }
        return;
    }
    static bool logged_depth = false;
    if (!logged_depth) {
        logged_depth = true;
        Gow3::Log(std::format("Temporal AA: depth is {:#x} ({}x{}, format {}, {} samples, via {})", z->base, z->w, z->h, int(z->fmt), z->samples,
                              bound == z ? "the resolve draw's depth" : "its DB target"));
    }
    // Evaluated at the first draw that samples the scene (DlaaEvaluate, from Draw): the transparents and particles drawn
    // over it until then belong to the input, and no jittered pixel reaches the post chain or the HUD unresolved.
    if (dlaa.fsr && !FsrResolved(scene, gl_clip)) return;
    // Keep the resolve as it is before its transparents: motion.comp compares both (FSR's reactive mask, the bloom's input).
    if (!dlaa.bloom || !tonemap || (hdr && (hdr->w != scene.w || hdr->h != scene.h || hdr->samples != 1 || !(hdr->t.usage & VK_IMAGE_USAGE_STORAGE_BIT)))) hdr = nullptr;
    const bool want_overlay = dlaa.motion_overlay && (dlaa.fsr_reactive || hdr);
    if (const u32 size = scene.w | scene.h << 16; want_overlay && dlaa.overlay_size != size) {
        for (auto* t : {&dlaa.overlay, &dlaa.reactive})
            if (t->img) graves.own.push_back(std::exchange(*t, {}));
        const auto make = [&](VkFormat format) {
            const Tex t = MakeImage(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, format, scene.w, scene.h, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                                    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, true);
            if (t.img) EndRendering(), ToGeneral(cmd, t.img, VK_IMAGE_ASPECT_COLOR_BIT);
            return t;
        };
        dlaa.overlay = make(VK_FORMAT_R8G8B8A8_UNORM);
        if (dlaa.fsr) dlaa.reactive = make(VK_FORMAT_R8_UNORM);
        dlaa.overlay_size = size;
    }
    const bool overlay = want_overlay && dlaa.overlay.img && (!dlaa.fsr || dlaa.reactive.img);
    if (overlay) {
        EndRendering();
        const VkImageCopy copy{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {scene.w, scene.h, 1}};
        vkCmdCopyImage(cmd, scene.t.img, VK_IMAGE_LAYOUT_GENERAL, dlaa.overlay.img, VK_IMAGE_LAYOUT_GENERAL, 1, &copy);
        Barrier(cmd, true);  // finish reading the opaque scene before blending transparency over it
    }
    dlaa.pending = {&scene, overlay ? hdr : nullptr, z, gl_clip, overlay};
    if (dlaa.pending.hdr) std::copy_n(tonemap, 8, dlaa.pending.tonemap);
}

void Renderer::Impl::DlaaEvaluate(bool can_rotate) {
    const Dlaa::Pending p = std::exchange(dlaa.pending, {});
    const Target& scene = *p.scene;
    const Target* const z = p.depth;
    const bool gl_clip = p.gl_clip;
    auto* const ngx = static_cast<NgxState*>(dlaa.ngx);
    const auto& camera = dlaa.camera;
    DlaaPush push{};
    if (!Reproject(camera.cur, camera.prev, push.reprojection)) {
        if (ngx) ngx->Fail("the current view-projection is not invertible; DLAA skipped this frame");
        return;
    }
    // Upscaling writes the display target directly. Native AA uses a separate output at scene size.
    const bool sr = dlaa.SrActive(scene.w, scene.h);
    const u32 out_w = sr ? dlaa.out_w : scene.w, out_h = sr ? dlaa.out_h : scene.h;
    const int perf = sr ? dlaa.perf_quality : kPerfQualityDlaa;
    Target* display = nullptr;  // SR only, resolved after EndRendering below
    const u32 want_size = scene.w | scene.h << 16;
    bool fresh_images = false;
    Target& output = dlaa.output;
    const bool native = ngx && !sr_possible && !sr;
    if (dlaa.size != want_size || !dlaa.mv.img || (!sr && !output.t.img)) {
        if (dlaa.mv.img) graves.own.push_back(std::exchange(dlaa.mv, {}));
        if (output.t.img) {
            graves.views.insert(graves.views.end(), output.owned_views.begin(), output.owned_views.end());
            for (auto [f, v] : output.attach)
                if (v && v != output.t.view) graves.views.push_back(v);
            for (auto [key, el] : output.views)
                if (el) pending_elements.emplace_back(u32(key >> 44), el);
            graves.own.push_back(output.t);
            output = {};
            std::atomic_ref(epoch).fetch_add(1, std::memory_order_release);
        }
        constexpr VkImageUsageFlags kOut = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                           VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        dlaa.mv = MakeImage(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R16G16_SFLOAT, scene.w, scene.h, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, true);
        if (!sr) {
            output.fmt = VK_FORMAT_R8G8B8A8_UNORM;
            if (native)
                output.t = MakeImage(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, output.fmt, scene.w, scene.h, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                                     kOut | VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 1, VK_IMAGE_CREATE_MUTABLE_FORMAT_BIT, true);
            if (!output.t.img)
                output.t = MakeImage(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, output.fmt, scene.w, scene.h, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                                     kOut, VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, true);
        }
        if (!dlaa.mv.img || (!sr && !output.t.img)) {
            Gow3::Log("Temporal AA disabled: image allocation failed");
            dlaa.on = false;
            return;
        }
        dlaa.size = want_size, fresh_images = true;
    }
    if (!dlaa.depth_view || dlaa.depth_view_img != z->t.img || dlaa.depth_view_base != z->base) {
        if (dlaa.depth_view) graves.views.push_back(std::exchange(dlaa.depth_view, VK_NULL_HANDLE));
        dlaa.depth_view = View(z->t.img, VK_IMAGE_VIEW_TYPE_2D, z->fmt, {VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1, 0, 1}, {}, z->t.usage);
        dlaa.depth_view_base = z->base, dlaa.depth_view_img = z->t.img;
        if (!dlaa.depth_view) {
            Gow3::Log("Temporal AA disabled: sampled depth view creation failed");
            dlaa.on = false;
            return;
        }
    }
    EndRendering(true);  // the scene's writes before the reads below, and out of the open pass
    if (fresh_images) {
        ToGeneral(cmd, dlaa.mv.img, VK_IMAGE_ASPECT_COLOR_BIT);
        if (!sr) ToGeneral(cmd, output.t.img, VK_IMAGE_ASPECT_COLOR_BIT);
    }
    if (sr) {
        display = DisplayTarget(scene);
        if (!display || !display->t.img) {
            Gow3::Log("Temporal AA disabled: display target unavailable");
            dlaa.on = false;
            Barrier(cmd, true);
            return;
        }
    }
    bool created = false;
    const int preset_value = ngx ? Gow3::NgxPresets[size_t(Gow3::Extras::Preset())] : 0;  // a menu change recreates the feature
    if (ngx && (!dlaa.feature || dlaa.feat_w != scene.w || dlaa.feat_h != scene.h || dlaa.feat_out_w != out_w || dlaa.feat_out_h != out_h || dlaa.feat_quality != perf ||
                dlaa.feat_preset != preset_value)) {
        if (ngx->feature) {
            WaitDeviceIdle();
            ngx->release_feature(ngx->feature);
            ngx->feature = nullptr, dlaa.feature = false;
        }
        if (sr) {
            // The SDK's NGX_DLSS_GET_OPTIMAL_SETTINGS: the callback fills OutWidth/OutHeight (NGX's recommended
            // render size for this output and quality) and the dynamic render range. Informational -- the guest
            // render size is fixed at startup from fixed ratios -- except that a render size outside the dynamic
            // range would make NGX refuse the feature, so that one case falls back here with a clear log.
            // The callback lives in the capability parameters (GetCapabilityParameters), as the SDK helper reads it.
            unsigned opt_w = 0, opt_h = 0, min_w = 0, min_h = 0, max_w = 0, max_h = 0;
            void* optimal = nullptr;
            NgxParameter* const caps = ngx->capabilities;
            NgxGetP(caps, "DLSSOptimalSettingsCallback", &optimal);
            if (optimal) {
                NgxSetUI(caps, "Width", out_w);
                NgxSetUI(caps, "Height", out_h);
                NgxSetI(caps, "PerfQualityValue", perf);
                NgxSetI(caps, "RTXValue", 0);
                if (!NgxFailed(reinterpret_cast<NgxResult (*)(NgxParameter*)>(optimal)(caps))) {
                    NgxGetUI(caps, "OutWidth", &opt_w);
                    NgxGetUI(caps, "OutHeight", &opt_h);
                    NgxGetUI(caps, "DLSS.Get.Dynamic.Min.Render.Width", &min_w);
                    NgxGetUI(caps, "DLSS.Get.Dynamic.Min.Render.Height", &min_h);
                    NgxGetUI(caps, "DLSS.Get.Dynamic.Max.Render.Width", &max_w);
                    NgxGetUI(caps, "DLSS.Get.Dynamic.Max.Render.Height", &max_h);
                }
            }
            if (opt_w && opt_h)
                Gow3::Log(std::format("DLSS: optimal render size for {}x{} output at {} quality is {}x{} (dynamic range {}x{}..{}x{}); the guest renders at {}x{}",
                                      out_w, out_h, PerfQualityName(perf), opt_w, opt_h, min_w, min_h, max_w, max_h, scene.w, scene.h));
            else
                Gow3::Log(std::format("DLSS: no optimal render size reported for {}x{} output at {} quality; the guest renders at {}x{}",
                                      out_w, out_h, PerfQualityName(perf), scene.w, scene.h));
            if ((min_w && scene.w < min_w) || (min_h && scene.h < min_h) || (max_w && scene.w > max_w) || (max_h && scene.h > max_h)) {
                Gow3::Log(std::format("DLSS: the guest render size {}x{} is outside NGX's dynamic range {}x{}..{}x{} for {}x{} output at {} quality; DLSS is off, the scene renders without it",
                                      scene.w, scene.h, min_w, min_h, max_w, max_h, out_w, out_h, PerfQualityName(perf)));
                dlaa.on = false;
                Barrier(cmd, true);
                return;
            }
        }
        NgxSetUI(ngx->params, "CreationNodeMask", 1);
        NgxSetUI(ngx->params, "VisibilityNodeMask", 1);
        NgxSetUI(ngx->params, "Width", scene.w);
        NgxSetUI(ngx->params, "Height", scene.h);
        NgxSetUI(ngx->params, "OutWidth", out_w);
        NgxSetUI(ngx->params, "OutHeight", out_h);
        NgxSetI(ngx->params, "PerfQualityValue", perf);
        NgxSetI(ngx->params, "DLSS.Feature.Create.Flags", kFlagMvLowRes);
        NgxSetI(ngx->params, "DLSS.Enable.Output.Subrects", 0);
        for (const char* name : {"DLSS.Hint.Render.Preset.DLAA", "DLSS.Hint.Render.Preset.Quality", "DLSS.Hint.Render.Preset.Balanced",
                                 "DLSS.Hint.Render.Preset.Performance", "DLSS.Hint.Render.Preset.UltraPerformance", "DLSS.Hint.Render.Preset.UltraQuality"})
            NgxSetUI(ngx->params, name, preset_value);
        const NgxResult r = ngx->create_feature(dev, cmd, kFeatureSuperSampling, ngx->params, &ngx->feature);
        if (NgxFailed(r) || !ngx->feature) {
            ngx->feature = nullptr;
            ngx->Fail(std::format("DLSS feature creation failed (0x{:08x}); DLAA is off", r));
            dlaa.on = false;
            Barrier(cmd, true);
            return;
        }
        dlaa.feature = true, dlaa.feat_w = scene.w, dlaa.feat_h = scene.h, dlaa.feat_out_w = out_w, dlaa.feat_out_h = out_h, dlaa.feat_quality = perf,
        dlaa.feat_preset = preset_value, created = true;
        const std::string preset_name = preset_value ? std::string(1, char('A' + preset_value - 1)) : "default";  // NGX numbers presets from A = 1
        if (sr)
            Gow3::Log(std::format("DLSS: NGX Super Resolution feature created: render {}x{}, output {}x{}, quality {}, preset {} (LDR)", scene.w, scene.h, out_w, out_h,
                                  PerfQualityName(perf), preset_name));
        else
            Gow3::Log(std::format("DLAA: NGX DLAA feature created at {}x{} (native resolution, quality DLAA, preset {}, LDR)", scene.w, scene.h, preset_name));
    }
    // Motion vectors from the depth reprojection.
    {
        push.size[0] = float(scene.w), push.size[1] = float(scene.h);
        push.jit_ndc[0] = -camera.jitter_x, push.jit_ndc[1] = -camera.jitter_y;
        push.object_jitter[0] = camera.jitter_x - camera.prev_jitter_x;
        push.object_jitter[1] = camera.jitter_y - camera.prev_jitter_y;
        push.z_remap = gl_clip ? 1.0f : 0.0f;
        const VkImageView color = p.overlay ? TargetAttachment(scene, VK_FORMAT_R8G8B8A8_UNORM) : VK_NULL_HANDLE;
        if (p.overlay && !color) return;
        push.flags = (dlaa.velocity_base ? 1u : 0u) | (p.hdr ? 2u : 0u);
        vkCmdPushConstants(cmd, dlaa.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push), dyn.pushed = false;
        constexpr VkImageLayout g = VK_IMAGE_LAYOUT_GENERAL;
        const VkDescriptorImageInfo in[]{{dlaa.point, dlaa.depth_view, g}, {VK_NULL_HANDLE, dlaa.mv.view, g},
                                         {dlaa.point, push.flags & 1u ? dlaa.objects.t.view : dlaa.depth_view, g}, {VK_NULL_HANDLE, dlaa.overlay.view, g},
                                         {dlaa.point, color, g}, {VK_NULL_HANDLE, dlaa.reactive.view, g}};
        VkWriteDescriptorSet w[std::size(in)];
        u32 count = 0;
        for (u32 b = 0; b < (p.overlay ? 6u : 3u); ++b)
            if (b != 5 || dlaa.fsr)
                w[count++] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, b, 0, 1,
                              b & 1 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &in[b]};
        TempLabel(cmd, p.overlay ? "Temporal AA motion and overlay" : "Temporal AA motion");
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, p.overlay ? dlaa.motion_overlay : dlaa.motion);
        PushDescriptors(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dlaa.layout, 0, count, w);
        vkCmdDispatch(cmd, (scene.w + 7) / 8, (scene.h + 7) / 8, 1);
        TempLabelEnd(cmd);
    }
    Barrier(cmd);  // motion writes before temporal reconstruction
    // Both backends reset history on creation, skipped frames and camera cuts.
    const bool reset = created || !dlaa.have_last || camera.seq != dlaa.last_seq + 1 || !MatricesNear(camera.prev, dlaa.last_cur);
    if (reset && !created && dlaa.have_last) {  // a reset rebuilds the output from this frame alone: count them by cause
        const bool gap = camera.seq != dlaa.last_seq + 1;
        (gap ? dlaa.resets_gap : dlaa.resets_cut)++;
        const auto now = std::chrono::steady_clock::now();
        if (now - dlaa.resets_since >= std::chrono::seconds(2)) {
            Gow3::Log(std::format("Temporal AA: history reset {} times since the last report ({} camera snapshots skipped or repeated, {} camera cuts; "
                                  "last: snapshot {} after {})", dlaa.resets_gap + dlaa.resets_cut, dlaa.resets_gap, dlaa.resets_cut, camera.seq, dlaa.last_seq));
            dlaa.resets_gap = dlaa.resets_cut = 0, dlaa.resets_since = now;
        }
    }
    if (dlaa.fsr) {
        if (!FsrEvaluate(scene, *z, sr ? display->t : output.t, reset)) {
            dlaa.on = false;
            Barrier(cmd, true);
            return;
        }
    } else {
        const VkImageView color_view = scene.fmt == VK_FORMAT_R8G8B8A8_SRGB ? TargetAttachment(scene, VK_FORMAT_R8G8B8A8_UNORM) : scene.t.view;
        if (!color_view) {
            Barrier(cmd, true);
            return;
        }
        const Target& dst = sr ? *display : output;
        const VkImageView output_view = sr || dst.fmt != VK_FORMAT_R8G8B8A8_UNORM ? TargetAttachment(dst, VK_FORMAT_R8G8B8A8_UNORM) : dst.t.view;
        if (!output_view) {
            Barrier(cmd, true);
            return;
        }
        // NGX ignores its own Sharpness: with sharpening on it writes RCAS's image, and RCAS writes the output from it.
        const bool sharpen = SharpenReady(out_w, out_h);
        NgxResource color = NgxImageResource(color_view, scene.t.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_FORMAT_R8G8B8A8_UNORM, scene.w, scene.h, false);
        NgxResource depth = NgxImageResource(dlaa.depth_view, z->t.img, VK_IMAGE_ASPECT_DEPTH_BIT, z->fmt, z->w, z->h, false);
        NgxResource motion = NgxImageResource(dlaa.mv.view, dlaa.mv.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_FORMAT_R16G16_SFLOAT, scene.w, scene.h, false);
        NgxResource result = NgxImageResource(sharpen ? rcas.image.view : output_view, sharpen ? rcas.image.img : dst.t.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_FORMAT_R8G8B8A8_UNORM, out_w, out_h, true);
        NgxSetP(ngx->params, "Color", &color);
        NgxSetP(ngx->params, "Depth", &depth);
        NgxSetP(ngx->params, "MotionVectors", &motion);
        NgxSetP(ngx->params, "Output", &result);
        NgxSetF(ngx->params, "Jitter.Offset.X", camera.jitter_x * float(scene.w) * 0.5f);
        NgxSetF(ngx->params, "Jitter.Offset.Y", -camera.jitter_y * float(scene.h) * 0.5f);
        NgxSetF(ngx->params, "Sharpness", 0.0f);
        NgxSetI(ngx->params, "Reset", reset ? 1 : 0);
        NgxSetF(ngx->params, "MV.Scale.X", 1.0f);
        NgxSetF(ngx->params, "MV.Scale.Y", 1.0f);
        NgxSetUI(ngx->params, "DLSS.Render.Subrect.Dimensions.Width", scene.w);
        NgxSetUI(ngx->params, "DLSS.Render.Subrect.Dimensions.Height", scene.h);
        NgxSetF(ngx->params, "FrameTimeDeltaInMsec", dlaa.frame_ms);
        TempLabel(cmd, sr ? "DLSS SR (NGX)" : "DLAA (NGX)");
        const NgxResult r = ngx->evaluate_feature(cmd, ngx->feature, ngx->params, nullptr);
        if (NgxFailed(r)) {
            TempLabelEnd(cmd);
            ngx->Fail(std::format("DLSS evaluation failed (0x{:08x})", r));
            if (++dlaa.eval_fails >= 3) {
                Gow3::Log("DLAA: NGX evaluation failed repeatedly; DLAA is off, the scene renders without DLAA");
                dlaa.on = false;
            }
            Barrier(cmd, true);
            return;
        }
        dlaa.eval_fails = 0, ngx->problem.clear();
        TempLabelEnd(cmd);
        if (sharpen) Barrier(cmd), Sharpen(rcas.image.view, output_view, out_w, out_h);  // after NGX's writes
    }
    bool rotate = native && can_rotate && scene.samples == 1 && (scene.t.usage & VK_IMAGE_USAGE_STORAGE_BIT) &&
                  (output.t.usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT);
    if (rotate && output.fmt != scene.fmt) {
        // NGX writes UNORM. Keep the guest target's original default view format across flips.
        if (VkImageView view = TargetAttachment(output, scene.fmt)) {
            output.attach[output.fmt] = output.t.view;
            output.t.view = view, output.fmt = scene.fmt;
        } else rotate = false;
    }
    if (rotate) {
        // Only the serial tail sees this result. Earlier draws still need the input when the workers record them.
        output.base = scene.base, output.w = scene.w, output.h = scene.h, output.pitch = scene.pitch, output.height = scene.height;
        output.samples = 1;
        dlaa.rotating_scene = const_cast<Target*>(&scene);
        if (!std::exchange(dlaa.rotating_scene->rotating, true)) std::atomic_ref(epoch).fetch_add(1, std::memory_order_release);
    } else if (!sr) {
        Barrier(cmd);
        const VkImageCopy ic{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {scene.w, scene.h, 1}};
        vkCmdCopyImage(cmd, output.t.img, VK_IMAGE_LAYOUT_GENERAL, scene.t.img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
    }
    if (sr) {
        Add(hz.w, display->t.img), Barrier(cmd, true);  // before what follows draws over or samples the display target
        BeginDisplayRedirect(scene);  // from here the scene's flip buffer stands redirected to the display target
    } else
        Add(hz.w, rotate ? output.t.img : scene.t.img), Barrier(cmd, true);
    dlaa.last_seq = camera.seq, dlaa.have_last = true, dlaa.evaluated = true;
    std::memcpy(dlaa.last_cur, camera.cur, sizeof(dlaa.last_cur));
    Gow3::DlaaCapture::jitter_ready.store(true, std::memory_order_relaxed);
    if (p.hdr) {
        dlaa.bloom_pending = {p.hdr, sr ? display : rotate ? &output : &scene};
        std::copy_n(p.tonemap, 8, dlaa.bloom_pending.tonemap);
    }
}

void Renderer::Impl::DlaaBloom() {
    const Dlaa::BloomPending b = std::exchange(dlaa.bloom_pending, {});
    const VkImageView source = TargetAttachment(*b.source, VK_FORMAT_R8G8B8A8_UNORM), hdr = TargetAttachment(*b.hdr, VK_FORMAT_R8G8B8A8_UNORM);
    if (!source || !hdr) return;
    EndRendering(true);  // the luminance pass's reads of the raw target
    BloomPush push{{}, b.hdr->w, b.hdr->h, b.source->w, b.source->h};
    std::copy_n(b.tonemap, 8, push.tonemap);
    vkCmdPushConstants(cmd, dlaa.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push), dyn.pushed = false;
    constexpr VkImageLayout g = VK_IMAGE_LAYOUT_GENERAL;
    const VkDescriptorImageInfo in[]{{dlaa.point, source, g}, {VK_NULL_HANDLE, hdr, g}, {dlaa.point, dlaa.overlay.view, g}};
    VkWriteDescriptorSet w[std::size(in)];
    for (u32 k = 0; k < std::size(in); ++k)
        w[k] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, k, 0, 1,
                k == 1 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &in[k]};
    TempLabel(cmd, "Temporal AA bloom input");
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dlaa.bloom);
    PushDescriptors(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dlaa.layout, 0, u32(std::size(w)), w);
    vkCmdDispatch(cmd, (push.w + 7) / 8, (push.h + 7) / 8, 1);
    TempLabelEnd(cmd);
    Add(hz.w, b.hdr->t.img), Barrier(cmd, true);
    static bool logged = false;
    if (!std::exchange(logged, true)) Gow3::Log(std::format("Temporal AA: bloom input from the {}x{} output", push.out_w, push.out_h));
}

void Renderer::Impl::CommitDlaaOutput() {
    Target& scene = *std::exchange(dlaa.rotating_scene, nullptr);
    Target& out = dlaa.output;
    // Keep the guest address and lifetime stamps in place. Views and bindless elements follow their VkImage.
    std::scoped_lock lock(targets_lock);
    std::swap(scene.t, out.t);
    scene.attach.swap(out.attach);
    scene.views.swap(out.views);
    scene.owned_views.swap(out.owned_views);
}

} // namespace Gpu
