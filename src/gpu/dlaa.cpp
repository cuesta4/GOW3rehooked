// SPDX-License-Identifier: GPL-2.0-or-later
// DLAA (NVIDIA DLSS Super Resolution at native resolution) on the scene: its resolve (SceneResolved in
// smaa.cpp) records the inputs, and the evaluation runs at the first later draw that samples the scene
// -- the post chain -- so the transparents and particles drawn in between are in the input and neither
// post nor HUD enters the temporal history. The output is copied back into the scene target, so the
// draws and the present that follow consume it. With an output size above the render size (SetNgxOutput,
// DLSS SR) NGX instead writes the host display target at output size and the scene's flip buffer is
// redirected to it for the rest of the frame (BeginDisplayRedirect); the copy back is DLAA-only.
//
// NGX is loaded dynamically from the installed NVIDIA driver (the NGX core) and talks to the DLSS
// feature library the core finds through the search paths given at initialization (the executable's
// directory and $GOW3_DLSS_DIR; nvngx_dlss.dll must be present there, as with any NGX application).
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
using NgxShutdownFn = NgxResult (*)(VkDevice);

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
        if (initialized && shutdown && dev) shutdown(dev);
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
    u32 has_objects;
};
static_assert(sizeof(DlaaPush) == 96);
} // namespace

void Renderer::SetDlaa(bool on) {
    d->dlaa.on = on && d->SetupDlaa();
    if (on && !d->dlaa.on) Gow3::Log("DLAA unavailable: its setup failed; the scene renders without DLAA");
}

void Renderer::SetNgxOutput(std::uint32_t out_w, std::uint32_t out_h, int perf_quality) {
    d->dlaa.out_w = out_w, d->dlaa.out_h = out_h, d->dlaa.perf_quality = perf_quality;
}

void Renderer::SetDlaaCamera(const Gow3::DlaaCapture::Snapshot& camera) {
    if (!d->stats.replay) d->dlaa.camera = camera;
}

bool Renderer::Impl::SetupDlaa() {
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
    // Search paths for the DLSS feature library: $GOW3_DLSS_DIR, then the executable's directory.
    std::error_code ec;
    std::vector<std::wstring> paths;
#ifdef _WIN32
    if (const char* env = std::getenv("GOW3_DLSS_DIR"); env && *env) paths.push_back(std::filesystem::path(env).wstring());
    wchar_t exe[MAX_PATH];
    if (GetModuleFileNameW(nullptr, exe, MAX_PATH)) paths.push_back(std::filesystem::path(exe).parent_path().wstring());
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
    if (const auto exe = std::filesystem::read_symlink("/proc/self/exe", ec); !ec) paths.push_back(wide(exe.parent_path().string()));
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
                                 : std::format("DLSS is unavailable (nvngx_dlss not found next to the executable or in GOW3_DLSS_DIR; init result {:#x}); DLAA is off",
                                               init_result));
    }
    if (NgxFailed(ngx->allocate_parameters(&ngx->params)) || !ngx->params)
        return fail("NGX parameter allocation failed; DLAA is off");
    dlaa.ngx = ngx;
    // The motion pipeline (dlaa/motion.comp): sampled depth in, storage motion out, matrices by push constant.
    constexpr VkDescriptorType kSampled = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, kStorage = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;
    const VkDescriptorSetLayoutBinding bindings[]{{0, kSampled, 1, VK_SHADER_STAGE_COMPUTE_BIT}, {1, kStorage, 1, VK_SHADER_STAGE_COMPUTE_BIT},
                                                  {2, kSampled, 1, VK_SHADER_STAGE_COMPUTE_BIT}};
    const VkDescriptorSetLayoutCreateInfo sci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO, nullptr,
                                              VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR, (u32)std::size(bindings), bindings};
    if (vkCreateDescriptorSetLayout(dev, &sci, nullptr, &dlaa.set) != VK_SUCCESS) return fail("DLAA motion descriptor layout failed; DLAA is off");
    const VkPushConstantRange pc{VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(DlaaPush)};
    const VkPipelineLayoutCreateInfo lci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dlaa.set, 1, &pc};
    if (vkCreatePipelineLayout(dev, &lci, nullptr, &dlaa.layout) != VK_SUCCESS) return fail("DLAA motion pipeline layout failed; DLAA is off");
    constexpr u32 kMotionSpv[]{
#include "dlaa_motion_spv.inc"
    };
    const VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kMotionSpv), kMotionSpv};
    VkShaderModule mod = VK_NULL_HANDLE;
    if (vkCreateShaderModule(dev, &mi, nullptr, &mod) != VK_SUCCESS) return fail("DLAA motion shader failed; DLAA is off");
    VkComputePipelineCreateInfo pci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
    pci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, mod, "main"};
    pci.layout = dlaa.layout;
    const VkResult created = vkCreateComputePipelines(dev, pipeline_cache, 1, &pci, nullptr, &dlaa.motion);
    vkDestroyShaderModule(dev, mod, nullptr);
    if (created != VK_SUCCESS) return fail("DLAA motion pipeline failed; DLAA is off");
    VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
    si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.magFilter = si.minFilter = VK_FILTER_NEAREST;
    if (vkCreateSampler(dev, &si, nullptr, &dlaa.point) != VK_SUCCESS) return fail("DLAA sampler failed; DLAA is off");
    // The SR transparency bias mask (dlaa/bias.comp) over the motion set layout (sampled, storage, sampled), without
    // push constants. Not fatal: without it SR evaluates with no mask (DlaaEvaluate checks `bias`).
    const VkPipelineLayoutCreateInfo bli{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 1, &dlaa.set, 0, nullptr};
    if (vkCreatePipelineLayout(dev, &bli, nullptr, &dlaa.bias_layout) == VK_SUCCESS) {
        constexpr u32 kBiasSpv[]{
#include "dlaa_bias_spv.inc"
        };
        const VkShaderModuleCreateInfo bmi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO, nullptr, 0, sizeof(kBiasSpv), kBiasSpv};
        VkShaderModule bmod = VK_NULL_HANDLE;
        if (vkCreateShaderModule(dev, &bmi, nullptr, &bmod) == VK_SUCCESS) {
            VkComputePipelineCreateInfo bci{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
            bci.stage = {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO, nullptr, 0, VK_SHADER_STAGE_COMPUTE_BIT, bmod, "main"};
            bci.layout = dlaa.bias_layout;
            vkCreateComputePipelines(dev, pipeline_cache, 1, &bci, nullptr, &dlaa.bias);
            vkDestroyShaderModule(dev, bmod, nullptr);
        }
    }
    if (!dlaa.bias) ngx->Fail("the DLSS SR transparency bias shader failed to build; SR runs without a bias mask");
    Gow3::Log("DLAA: NVIDIA NGX Super Resolution available; the DLAA feature engages at the first scene resolve");
    return true;
}

void Renderer::Impl::DestroyDlaa() {
    Gow3::DlaaCapture::jitter_ready.store(false, std::memory_order_relaxed);
    if (dlaa.mv.img) FreeImage(dlaa.mv);
    if (dlaa.output.img) FreeImage(dlaa.output);
    if (dlaa.opaque.img) FreeImage(dlaa.opaque);
    if (dlaa.mask.img) FreeImage(dlaa.mask);
    if (dlaa.objects.t.img) FreeImage(dlaa.objects.t);
    vkDestroyImageView(dev, dlaa.depth_view, nullptr);
    vkDestroyImageView(dev, dlaa.opaque_view, nullptr);
    vkDestroyPipeline(dev, dlaa.motion, nullptr);
    vkDestroyPipeline(dev, dlaa.bias, nullptr);
    vkDestroyPipelineLayout(dev, dlaa.bias_layout, nullptr);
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
    dlaa.velocity_base = 0, dlaa.walk_resolved = false;
    if (dlaa.pending.scene) {  // no draw sampled the scene after its resolve: no post chain to anchor on
        dlaa.pending = {};
        if (!dlaa.logged_no_anchor) {
            dlaa.logged_no_anchor = true;
            Gow3::Log("DLAA: a submission resolved the scene but never sampled it afterwards; DLAA skipped it");
        }
    }
    if (stats.replay) return;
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
    TempLabel(cmd, "DLAA object motion clear");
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
    if (it->second == kSceneResolveOrbHash || it->second == kSceneResolve1xOrbHash) return dlaa.walk_resolved = true;
    return IsDlaaVelocityResolve(it->second);
}

void Renderer::Impl::DlaaUnknownVelocityDraw(u64 vs, u64 ps) {
    static std::mutex lock;
    static std::vector<std::pair<u64, u64>> seen;
    std::scoped_lock guard(lock);
    if (seen.size() >= 32 || std::find(seen.begin(), seen.end(), std::pair{vs, ps}) != seen.end()) return;
    seen.push_back({vs, ps});
    Gow3::Log(std::format("DLAA: VelocityPass draw with shaders outside the object-motion list (vs {:016x}, ps {:016x}); "
                          "its pixels keep the camera motion", vs, ps));
}

void Renderer::Impl::DlaaResolved(const Target& scene, const Target* bound, u64 db_base, bool gl_clip) {
    if (stats.trace || stats.replay) return;  // diagnostics replay a frame as recorded; DLAA stays out of it
    auto* const ngx = static_cast<NgxState*>(dlaa.ngx);
    if (!ngx || !ngx->params) return;
    if (scene.fmt != VK_FORMAT_R8G8B8A8_UNORM && scene.fmt != VK_FORMAT_R8G8B8A8_SRGB) return;
    const auto& camera = dlaa.camera;
    if (dlaa.have_last && dlaa.last_seq == camera.seq) return;
    // The camera jitters only while frames reach the evaluation below: a skipped frame would show it raw.
    Gow3::DlaaCapture::jitter_ready.store(false, std::memory_order_relaxed);
    if (!camera.seq) {
        if (!dlaa.logged_no_snap) {
            dlaa.logged_no_snap = true;
            Gow3::Log("DLAA: no camera snapshot for this frame; the scene renders without DLAA");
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
            Gow3::Log(std::format("DLAA: no resolved single-sampled depth at the scene resolve (db {:#x}); DLAA skipped", db_base));
        }
        return;
    }
    static bool logged_depth = false;
    if (!logged_depth) {
        logged_depth = true;
        Gow3::Log(std::format("DLAA: depth for NGX is {:#x} ({}x{}, format {}, {} samples, via {})", z->base, z->w, z->h, int(z->fmt), z->samples,
                              bound == z ? "the resolve draw's depth" : "its DB target"));
    }
    // In SR the resolved opaque scene is copied aside now, before the transparents: DlaaEvaluate differences the
    // input against it into the bias mask (transparents have no motion vectors and ghost in the enlarged history).
    // SR only -- DLAA's path is unchanged. No copy if the images cannot be made: SR then runs without a mask.
    if (dlaa.SrActive(scene.w, scene.h)) {
        const u32 want = scene.w | scene.h << 16;
        bool fresh = false;
        if (!dlaa.opaque.img || !dlaa.mask.img || dlaa.opaque_size != want || dlaa.opaque_fmt != scene.fmt) {
            if (dlaa.opaque.img) graves.own.push_back(dlaa.opaque), dlaa.opaque = {};
            if (dlaa.mask.img) graves.own.push_back(dlaa.mask), dlaa.mask = {};
            if (dlaa.opaque_view) graves.views.push_back(std::exchange(dlaa.opaque_view, VK_NULL_HANDLE));
            dlaa.opaque_size = 0, dlaa.opaque_fmt = VK_FORMAT_UNDEFINED;
            // The copy source is the scene image itself, so `opaque` takes its format (flip buffers alternate UNORM/SRGB).
            dlaa.opaque = MakeImage(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, scene.fmt, scene.w, scene.h, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                                    VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, true);
            dlaa.mask = MakeImage(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8_UNORM, scene.w, scene.h, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                                  VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, true);
            if (dlaa.opaque.img)
                dlaa.opaque_view = View(dlaa.opaque.img, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}, {}, dlaa.opaque.usage);
            if (!dlaa.opaque.img || !dlaa.mask.img || !dlaa.opaque_view) {
                if (dlaa.opaque.img) graves.own.push_back(dlaa.opaque), dlaa.opaque = {};
                if (dlaa.mask.img) graves.own.push_back(dlaa.mask), dlaa.mask = {};
                if (dlaa.opaque_view) graves.views.push_back(std::exchange(dlaa.opaque_view, VK_NULL_HANDLE));
                ngx->Fail("DLSS SR transparency-bias image allocation failed; SR runs without a bias mask");
            } else
                dlaa.opaque_size = want, dlaa.opaque_fmt = scene.fmt, fresh = true;
        }
        if (dlaa.opaque.img && dlaa.mask.img) {
            EndRendering(true);  // the resolve's writes before the copy (as in SceneResolved's SMAA path)
            if (fresh) ToGeneral(cmd, dlaa.opaque.img, VK_IMAGE_ASPECT_COLOR_BIT), ToGeneral(cmd, dlaa.mask.img, VK_IMAGE_ASPECT_COLOR_BIT);
            const VkImageCopy ic{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {scene.w, scene.h, 1}};
            TempLabel(cmd, "DLSS opaque scene copy");
            vkCmdCopyImage(cmd, scene.t.img, VK_IMAGE_LAYOUT_GENERAL, dlaa.opaque.img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
            TempLabelEnd(cmd);
            Add(hz.w, dlaa.opaque.img), Barrier(cmd, true);  // before the transparents draw over the scene
        }
    }
    // Evaluated at the first draw that samples the scene (DlaaEvaluate, from Draw): the transparents and particles drawn
    // over it until then belong to the input, and no jittered pixel reaches the post chain or the HUD unresolved.
    dlaa.pending = {&scene, z, gl_clip};
}

void Renderer::Impl::DlaaEvaluate() {
    const Dlaa::Pending p = std::exchange(dlaa.pending, {});
    const Target& scene = *p.scene;
    const Target* const z = p.depth;
    const bool gl_clip = p.gl_clip;
    auto* const ngx = static_cast<NgxState*>(dlaa.ngx);
    if (!ngx || !ngx->params) return;
    const auto& camera = dlaa.camera;
    DlaaPush push{};
    if (!Reproject(camera.cur, camera.prev, push.reprojection)) {
        ngx->Fail("the current view-projection is not invertible; DLAA skipped this frame");
        return;
    }
    // SR when an output size is set and differs from the render size: NGX writes the display target at output
    // size (no copy back, BeginDisplayRedirect below), DLAA writes `output` here. The feature is made for
    // render -> output and recreated when the render size, output size or quality changes.
    const bool sr = dlaa.SrActive(scene.w, scene.h);
    const u32 out_w = sr ? dlaa.out_w : scene.w, out_h = sr ? dlaa.out_h : scene.h;
    const int perf = sr ? dlaa.perf_quality : kPerfQualityDlaa;
    Target* display = nullptr;  // SR only, resolved after EndRendering below
    const u32 want_size = scene.w | scene.h << 16;
    bool fresh_images = false;
    // The flip buffers differ in format (UNORM and SRGB images); the output is UNORM for both, so only the size matters.
    if (dlaa.size != want_size || !dlaa.mv.img || !dlaa.output.img) {
        for (Tex* t : {&dlaa.mv, &dlaa.output})
            if (t->img) graves.own.push_back(*t), *t = {};
        constexpr VkImageUsageFlags kOut = VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                                           VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        dlaa.mv = MakeImage(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R16G16_SFLOAT, scene.w, scene.h, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                            VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, true);
        dlaa.output = MakeImage(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, VK_FORMAT_R8G8B8A8_UNORM, scene.w, scene.h, 1, 1,
                                VK_SAMPLE_COUNT_1_BIT, kOut, VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, true);
        if (!dlaa.mv.img || !dlaa.output.img) {
            ngx->Fail("DLAA image allocation failed; DLAA is off");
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
            ngx->Fail("DLAA sampled depth view creation failed; DLAA is off");
            dlaa.on = false;
            return;
        }
    }
    EndRendering(true);  // the scene's writes before the reads below, and out of the open pass
    if (fresh_images) ToGeneral(cmd, dlaa.mv.img, VK_IMAGE_ASPECT_COLOR_BIT), ToGeneral(cmd, dlaa.output.img, VK_IMAGE_ASPECT_COLOR_BIT);
    if (sr) {
        display = DisplayTarget(scene);
        if (!display || !display->t.img) {
            ngx->Fail("the DLSS SR display target is unavailable; DLSS is off");
            dlaa.on = false;
            Barrier(cmd, true);
            return;
        }
        // Display targets live in GENERAL like every target; one seen for the first time (made mid-frame, ahead
        // of the prologue's fresh transitions) is brought there now. NGX rewrites it whole, so nothing is lost.
        if (dlaa.display_img != display->t.img) ToGeneral(cmd, display->t.img, VK_IMAGE_ASPECT_COLOR_BIT), dlaa.display_img = display->t.img;
    }
    bool created = false;
    if (!dlaa.feature || dlaa.feat_w != scene.w || dlaa.feat_h != scene.h || dlaa.feat_out_w != out_w || dlaa.feat_out_h != out_h || dlaa.feat_quality != perf) {
        if (ngx->feature) {
            { std::scoped_lock lock(*queue_lock); vkDeviceWaitIdle(dev); }
            ngx->release_feature(ngx->feature);
            ngx->feature = nullptr, dlaa.feature = false;
        }
        if (sr) {
            // The SDK's NGX_DLSS_GET_OPTIMAL_SETTINGS: the callback fills OutWidth/OutHeight (NGX's recommended
            // render size for this output and quality) and the dynamic render range. Informational -- the guest
            // render size is fixed at startup from fixed ratios -- except that a render size outside the dynamic
            // range would make NGX refuse the feature, so that one case falls back here with a clear log.
            unsigned opt_w = 0, opt_h = 0, min_w = 0, min_h = 0, max_w = 0, max_h = 0;
            void* optimal = nullptr;
            NgxGetP(ngx->params, "DLSSOptimalSettingsCallback", &optimal);
            if (optimal) {
                NgxSetUI(ngx->params, "Width", out_w);
                NgxSetUI(ngx->params, "Height", out_h);
                NgxSetI(ngx->params, "PerfQualityValue", perf);
                NgxSetI(ngx->params, "RTXValue", 0);
                reinterpret_cast<void (*)(NgxParameter*)>(optimal)(ngx->params);
                NgxGetUI(ngx->params, "OutWidth", &opt_w);
                NgxGetUI(ngx->params, "OutHeight", &opt_h);
                NgxGetUI(ngx->params, "DLSS.Get.Dynamic.Min.Render.Width", &min_w);
                NgxGetUI(ngx->params, "DLSS.Get.Dynamic.Min.Render.Height", &min_h);
                NgxGetUI(ngx->params, "DLSS.Get.Dynamic.Max.Render.Width", &max_w);
                NgxGetUI(ngx->params, "DLSS.Get.Dynamic.Max.Render.Height", &max_h);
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
            NgxSetUI(ngx->params, name, 0);  // 0: the DLSS library's default model
        const NgxResult r = ngx->create_feature(dev, cmd, kFeatureSuperSampling, ngx->params, &ngx->feature);
        if (NgxFailed(r) || !ngx->feature) {
            ngx->feature = nullptr;
            ngx->Fail(std::format("DLSS feature creation failed (0x{:08x}); DLAA is off", r));
            dlaa.on = false;
            Barrier(cmd, true);
            return;
        }
        dlaa.feature = true, dlaa.feat_w = scene.w, dlaa.feat_h = scene.h, dlaa.feat_out_w = out_w, dlaa.feat_out_h = out_h, dlaa.feat_quality = perf, created = true;
        if (sr)
            Gow3::Log(std::format("DLSS: NGX Super Resolution feature created: render {}x{}, output {}x{}, quality {} (LDR)", scene.w, scene.h, out_w, out_h, PerfQualityName(perf)));
        else
            Gow3::Log(std::format("DLAA: NGX DLAA feature created at {}x{} (native resolution, quality DLAA, LDR)", scene.w, scene.h));
    }
    // Motion vectors from the depth reprojection.
    {
        push.size[0] = float(scene.w), push.size[1] = float(scene.h);
        push.jit_ndc[0] = -camera.jitter_x, push.jit_ndc[1] = -camera.jitter_y;
        push.object_jitter[0] = camera.jitter_x - camera.prev_jitter_x;
        push.object_jitter[1] = camera.jitter_y - camera.prev_jitter_y;
        push.z_remap = gl_clip ? 1.0f : 0.0f;
        push.has_objects = dlaa.velocity_base != 0;
        vkCmdPushConstants(cmd, dlaa.layout, VK_SHADER_STAGE_COMPUTE_BIT, 0, sizeof(push), &push), dyn.pushed = false;
        constexpr VkImageLayout g = VK_IMAGE_LAYOUT_GENERAL;
        const VkDescriptorImageInfo in[]{{dlaa.point, dlaa.depth_view, g}, {VK_NULL_HANDLE, dlaa.mv.view, g},
                                         {dlaa.point, push.has_objects ? dlaa.objects.t.view : dlaa.depth_view, g}};
        VkWriteDescriptorSet w[std::size(in)];
        for (u32 b = 0; b < std::size(in); ++b)
            w[b] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, b, 0, 1,
                    b == 1 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &in[b]};
        TempLabel(cmd, "DLAA motion");
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dlaa.motion);
        PushDescriptors(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dlaa.layout, 0, (u32)std::size(w), w);
        vkCmdDispatch(cmd, (scene.w + 7) / 8, (scene.h + 7) / 8, 1);
        TempLabelEnd(cmd);
    }
    Barrier(cmd);  // the motion writes before NGX reads them
    const VkImageView color_view = scene.fmt == VK_FORMAT_R8G8B8A8_SRGB ? TargetAttachment(scene, VK_FORMAT_R8G8B8A8_UNORM) : scene.t.view;
    // SR transparency bias mask: the input against the opaque scene copied at the resolve (dlaa/bias.comp).
    // SR only -- upscaling enlarges the ghost trails of the MV-less transparents; DLAA keeps its validated path.
    const bool bias_ok = sr && dlaa.bias && dlaa.mask.img && dlaa.opaque_view && color_view;
    if (bias_ok) {
        constexpr VkImageLayout g = VK_IMAGE_LAYOUT_GENERAL;
        const VkDescriptorImageInfo in[]{{dlaa.point, color_view, g}, {VK_NULL_HANDLE, dlaa.mask.view, g}, {dlaa.point, dlaa.opaque_view, g}};
        VkWriteDescriptorSet w[std::size(in)];
        for (u32 b = 0; b < std::size(in); ++b)
            w[b] = {VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET, nullptr, VK_NULL_HANDLE, b, 0, 1,
                    b == 1 ? VK_DESCRIPTOR_TYPE_STORAGE_IMAGE : VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, &in[b]};
        TempLabel(cmd, "DLSS transparency bias");
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dlaa.bias);
        PushDescriptors(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, dlaa.bias_layout, 0, (u32)std::size(w), w);
        vkCmdDispatch(cmd, (scene.w + 7) / 8, (scene.h + 7) / 8, 1);
        TempLabelEnd(cmd);
        Barrier(cmd);  // the mask writes before NGX reads it
    }
    // NGX evaluation: render resolution in, output resolution out in SR (native in DLAA), the applied jitter in
    // render pixels, history kept unless reset (feature creation -- an output-size change recreates it -- or a cut).
    const bool reset = created || !dlaa.have_last || camera.seq != dlaa.last_seq + 1 || !MatricesNear(camera.prev, dlaa.last_cur);
    {
        if (!color_view) {
            Barrier(cmd, true);
            return;
        }
        const VkImageView output_view = sr ? TargetAttachment(*display, VK_FORMAT_R8G8B8A8_UNORM) : dlaa.output.view;
        if (!output_view) {
            Barrier(cmd, true);
            return;
        }
        NgxResource color = NgxImageResource(color_view, scene.t.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_FORMAT_R8G8B8A8_UNORM, scene.w, scene.h, false);
        NgxResource depth = NgxImageResource(dlaa.depth_view, z->t.img, VK_IMAGE_ASPECT_DEPTH_BIT, z->fmt, z->w, z->h, false);
        NgxResource motion = NgxImageResource(dlaa.mv.view, dlaa.mv.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_FORMAT_R16G16_SFLOAT, scene.w, scene.h, false);
        // SR: the display target at output size (no copy back; BeginDisplayRedirect below). DLAA: `output`, copied back.
        NgxResource output = NgxImageResource(output_view, sr ? display->t.img : dlaa.output.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_FORMAT_R8G8B8A8_UNORM,
                                             sr ? display->w : scene.w, sr ? display->h : scene.h, true);
        NgxResource bias_mask = bias_ok ? NgxImageResource(dlaa.mask.view, dlaa.mask.img, VK_IMAGE_ASPECT_COLOR_BIT, VK_FORMAT_R8_UNORM, scene.w, scene.h, false)
                                        : NgxResource{};
        NgxSetP(ngx->params, "Color", &color);
        NgxSetP(ngx->params, "Depth", &depth);
        NgxSetP(ngx->params, "MotionVectors", &motion);
        NgxSetP(ngx->params, "Output", &output);
        if (sr) {  // reseated every SR evaluation: null where no mask was computed this frame
            NgxSetP(ngx->params, "DLSS.Input.Bias.Current.Color.Mask", bias_ok ? &bias_mask : nullptr);
            NgxSetUI(ngx->params, "DLSS.Input.Bias.Current.Color.Mask.Subrect.Base.X", 0);
            NgxSetUI(ngx->params, "DLSS.Input.Bias.Current.Color.Mask.Subrect.Base.Y", 0);
        }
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
        if (!sr) {  // DLAA: the NGX output goes back into the scene; SR already wrote the display target
            Barrier(cmd);  // the NGX writes before the copy back
            const VkImageCopy ic{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {scene.w, scene.h, 1}};
            vkCmdCopyImage(cmd, dlaa.output.img, VK_IMAGE_LAYOUT_GENERAL, scene.t.img, VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
        }
        TempLabelEnd(cmd);
    }
    if (sr) {
        Add(hz.w, display->t.img), Barrier(cmd, true);  // before what follows draws over or samples the display target
        BeginDisplayRedirect(scene);  // from here the scene's flip buffer stands redirected to the display target
    } else
        Add(hz.w, scene.t.img), Barrier(cmd, true);  // before what follows draws over the scene or samples it
    dlaa.last_seq = camera.seq, dlaa.have_last = true;
    std::memcpy(dlaa.last_cur, camera.cur, sizeof(dlaa.last_cur));
    Gow3::DlaaCapture::jitter_ready.store(true, std::memory_order_relaxed);
}
} // namespace Gpu
