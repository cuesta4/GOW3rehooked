// SPDX-License-Identifier: GPL-2.0-or-later
#include "gpu/vk_gpu.h"
#include "gpu/device.h"
#include "gpu/textures.h"
#include "gpu/renderer_impl.h"
#include "gpu/shaders/shader_recipes.h"
#include "gpu/shaders/gcn_internal.h"
#include "main/cpu.h"
#include "patches/extras.h"
#include "debug/cpu_probe.h"  // TEMP blocks sampling
#include <limits>

namespace Gpu {
namespace {
// ---- Draw-state & shadow-projection helpers ----

// SDK clear: a clip-space rectangle without vertex fetches, and four uniform color components packed to half floats.
constexpr u32 kClearPs[]{0xBEEB03FF, 7, 0xC2800500, 0xBF8C007F, 0x7E000200, 0x7E020201, 0x7E040202,
                         0x7E060203, 0x5E000300, 0x5E020702, 0xF8001C0F, 0x00000100, 0xBF810000};

// The shadow projection VS passes -clip.xy with w = 1 for this transform.
bool ShadowQuad(u64 key, const Gcn::Input& in, std::span<const u32> table) {
    static const u64 program = PieceHash::UsesAes()
        ? ProgramKey(Gcn::Stage::Vertex, 0xd2b827215e1535ffull, 0x9b6d3e622fbdec47ull, 0x18, false, false)
        : ProgramKey(Gcn::Stage::Vertex, 0x99146c4de28c2c12ull, 0x3fa078268c502bbcull, 0x18, false, false);
    constexpr u32 transform[]{0x3f800000, 0, 0, 0, 0, 0x3f800000, 0, 0, 0, 0, 0, 0, 0, 0, 0xbf800000, 0x3f800000};
    return key == program && in.rsrc1 == 0xc00c1 && in.code.size() == 56 && in.fetch.size() == 6 && table.size() >= 20 &&
           std::equal(std::begin(transform), std::end(transform), table.begin() + 4);
}

bool ShadowProjection(u64 key, const Gcn::Input& in, std::span<const u32> table, std::span<const u32* const> desc) {
    static const u64 program = ProgramKey(Gcn::Stage::Pixel, PieceHash::UsesAes() ? 0xd6d546646a8fc599ull : 0x06901769a0c140efull,
                                          0, 0x20, false, false);
    constexpr u32 depth_sampler[]{0x12, 0, 0x01000000, 0};
    constexpr u32 atlas_sampler[]{0xb0b6, 0, 0x02500000, 0x80000000};
    // The scene depth is R32 float, sampled at LOD 0, and the atlas uses fixed LOD 0 PCF.
    return key == program && in.rsrc1 == 0xc0101 && in.code.size() == 88 && table.size() == 44 &&
           table[40] && table[41] && table[42] && table[43] &&
           desc.size() == 4 && desc[0] && desc[1] && desc[2] && desc[3] &&
           (desc[0][1] >> 20 & 0x3ff) == (4 | 7 << 6) && desc[0][3] >> 28 == 9 && (desc[0][3] & 7) == 4 &&
           std::equal(std::begin(depth_sampler), std::end(depth_sampler), desc[1]) &&
           std::equal(std::begin(atlas_sampler), std::end(atlas_sampler), desc[3]);
}

VkRect2D ShadowScissor(VkRect2D sc, const VkViewport& vp, std::span<const u32> table) {
    struct Point { double x, y; };
    struct Plane { double x, y, c, error, inv_z; };
    std::array<double, 24> p;
    for (size_t i = 0; i < p.size(); ++i) {
        p[i] = F(table[16 + i]);
        if (!std::isfinite(p[i])) return sc;
    }
    constexpr double epsilon = 32 * std::numeric_limits<float>::epsilon();
    std::array<Plane, 4> planes;
    for (size_t i = 0; i < 2; ++i) {
        if (p[16 + i] <= 0) return sc;
        const double limit = 1 / p[16 + i];
        const double x = p[i], y = p[4 + i], a = -p[8 + i] * p[20], b = -p[12 + i] * p[21];
        const double c = p[8 + i] * p[22], d = p[12 + i] * p[23];
        const double slope_err = epsilon * (1 + std::abs(x) + std::abs(y) + std::abs(a) + std::abs(b));
        const double offset_err = epsilon * (1 + std::abs(c) + std::abs(d) + limit);
        // The atlas coordinate is z * (x * ndc.x + y * ndc.y + a + b) + c + d.
        planes[i * 2] = {x, y, a + b, slope_err, c + d + offset_err};
        planes[i * 2 + 1] = {-x, -y, -a - b, slope_err, limit - c - d + offset_err};
    }
    if (std::ranges::all_of(planes, [](Plane p) { return p.inv_z >= 0; })) return sc;  // z = 0 can contribute everywhere

    Point lo{1, 1}, hi{-1, -1};
    Point buffers[2][16];
    for (double sign : {1.0, -1.0}) {
        Point* polygon = buffers[0];
        Point* next = buffers[1];
        constexpr Point screen[]{{-1, -1}, {1, -1}, {1, 1}, {-1, 1}};
        std::copy(std::begin(screen), std::end(screen), polygon);
        size_t count = 4;
        auto clip = [&](double x, double y, double c) {
            if (!count) return;
            size_t n = 0;
            Point a = polygon[count - 1];
            double da = x * a.x + y * a.y + c;
            for (size_t k = 0; k < count; ++k) {
                const Point b = polygon[k];
                const double db = x * b.x + y * b.y + c;
                if ((da < 0 && db > 0) || (da > 0 && db < 0)) {
                    const double t = da / (da - db);
                    next[n++] = {std::lerp(a.x, b.x, t), std::lerp(a.y, b.y, t)};
                }
                if (db >= 0) next[n++] = b;
                a = b, da = db;
            }
            std::swap(polygon, next);
            count = n;
        };
        // Eliminate 1/abs(z): every upper bound must allow zero and every lower bound.
        for (Plane upper : planes) {
            if (upper.inv_z > 0) continue;
            const double uc = sign * upper.c + upper.error;
            clip(sign * upper.x, sign * upper.y, uc);
            if (upper.inv_z == 0) continue;
            for (Plane lower : planes) {
                if (lower.inv_z <= 0) continue;
                const double lc = sign * lower.c + lower.error;
                clip(sign * (upper.x * lower.inv_z - lower.x * upper.inv_z),
                     sign * (upper.y * lower.inv_z - lower.y * upper.inv_z), uc * lower.inv_z - lc * upper.inv_z);
            }
        }
        for (size_t k = 0; k < count; ++k) {
            const Point p = polygon[k];
            lo = {std::min(lo.x, p.x), std::min(lo.y, p.y)};
            hi = {std::max(hi.x, p.x), std::max(hi.y, p.y)};
        }
    }
    if (lo.x > hi.x || lo.y > hi.y) return sc;
    auto axis = [](double a, double b, double origin, double span, int offset, u32 extent) {
        a = origin + (a + 1) * span / 2, b = origin + (b + 1) * span / 2;
        const double end = double(offset) + extent;
        // Round outward and keep the quads at the projection edge intact.
        const int first = int(std::clamp(std::floor(std::min(a, b)) - 2, double(offset), end));
        const int last = int(std::clamp(std::ceil(std::max(a, b)) + 2, double(first), end));
        return std::pair{first, u32(last - first)};
    };
    const auto [x, w] = axis(lo.x, hi.x, vp.x, vp.width, sc.offset.x, sc.extent.width);
    const auto [y, h] = axis(lo.y, hi.y, vp.y, vp.height, sc.offset.y, sc.extent.height);
    return {{x, y}, {w, h}};
}

// Early tests must not suppress guest side effects or change discarded/depth-exporting fragments.
bool BlendShaderSafe(std::span<const u32> code, u64 hash, u32 rsrc2, u32 layout) {
    static std::mutex mutex;
    static std::map<std::tuple<u64, u32, u32>, bool> checked;
    std::scoped_lock lock(mutex);
    const auto key = std::tuple{hash, rsrc2, layout & 0xff};
    if (auto it = checked.find(key); it != checked.end()) return it->second;
    Gcn::Input in;
    in.code = code, in.rsrc2 = rsrc2;
    const Gcn::Analysis a = Gcn::Analyze(in);
    bool safe = a.error.empty() && a.program && !a.stored && !a.program->exec_dynamic && a.program->labels.empty() &&
                std::none_of(a.slots.begin(), a.slots.end(), [](const Gcn::Slot& s) { return s.kind == Gcn::SlotKind::Storage; });
    u32 exports = 0;
    if (safe) {
        const auto& insts = a.program->insts;
        for (size_t k = 0; k < insts.size(); ++k) {
            const auto& i = insts[k];
            if (i.enc == Gcn::DS || i.enc == Gcn::MUBUF || i.enc == Gcn::MTBUF || (i.enc == Gcn::SOPP && i.op == 1 && k + 1 != insts.size())) safe = false;
            if (i.enc == Gcn::VINTRP && i.op != 2) {
                static constexpr u32 sizes[]{2, 2, 2, 3, 2, 2, 2, 1};
                const u32 source = i.w0 & 0xff;
                for (u32 g = 0, base = 0; g < 8; ++g)
                    if (layout >> g & 1) {
                        if (source >= base && source < base + sizes[g] && (g == 0 || g == 4)) safe = false;
                        base += sizes[g];
                    }
            }
            if (i.enc == Gcn::EXP) safe &= (i.w0 >> 4 & 0x3f) == 0, ++exports;
        }
        safe &= exports == 1;
    }
    return checked.emplace(key, safe).first->second;
}

VkStencilOp StencilOp(u32 f) {
    static constexpr VkStencilOp t[]{VK_STENCIL_OP_KEEP, VK_STENCIL_OP_ZERO, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE, VK_STENCIL_OP_REPLACE,
                                     VK_STENCIL_OP_INCREMENT_AND_CLAMP, VK_STENCIL_OP_DECREMENT_AND_CLAMP, VK_STENCIL_OP_INVERT,
                                     VK_STENCIL_OP_INCREMENT_AND_WRAP, VK_STENCIL_OP_DECREMENT_AND_WRAP};
    return f < std::size(t) ? t[f] : VK_STENCIL_OP_KEEP;
}
} // namespace

// ---- Thread-local per-recorder state, setup & public Renderer lifecycle ----

thread_local Renderer::Impl::DynState Renderer::Impl::dyn;
thread_local Hazards Renderer::Impl::hz;
thread_local Renderer::Impl::Prepared Renderer::Impl::prep;
thread_local Renderer::Impl::Memo Renderer::Impl::memo;


bool Renderer::Impl::Setup(std::string& error, bool upload_on_main) {
    LoadDeviceFunctions();

    const auto set_msaa = [&](const VkPhysicalDeviceLimits& l) {
        const VkSampleCountFlags m = l.framebufferColorSampleCounts & l.framebufferDepthSampleCounts &
                                     l.framebufferStencilSampleCounts & l.sampledImageColorSampleCounts &
                                     l.sampledImageDepthSampleCounts;
        msaa_samples = m ? m : VK_SAMPLE_COUNT_1_BIT;
    };
    if (caps.path == ShaderPath::Objects) {  // a driver binary only loads on the GPU and driver that made it, with the bindless layout it was made against
        VkPhysicalDeviceShaderObjectPropertiesEXT so{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_SHADER_OBJECT_PROPERTIES_EXT};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &so};
        vkGetPhysicalDeviceProperties2(pd, &p2);
        set_msaa(p2.properties.limits);
        struct { u8 uuid[VK_UUID_SIZE]; u32 version, vendor, device, driver, layout[3]; } id{};
        std::memcpy(id.uuid, so.shaderBinaryUUID, VK_UUID_SIZE);
        id.version = so.shaderBinaryVersion, id.vendor = p2.properties.vendorID, id.device = p2.properties.deviceID, id.driver = p2.properties.driverVersion;
        id.layout[0] = kTextures, id.layout[1] = kSamplers, id.layout[2] = kStorage;
        binary_seed = ::Gpu::PieceHash::DriverKey(&id, sizeof(id));
    } else {
        VkPhysicalDeviceProperties p{};
        vkGetPhysicalDeviceProperties(pd, &p);
        set_msaa(p.limits);
        struct { u8 uuid[VK_UUID_SIZE]; u32 path, vendor, device, driver, layout[3]; } id{};
        std::memcpy(id.uuid, p.pipelineCacheUUID, VK_UUID_SIZE);
        id.path = u32(caps.path), id.vendor = p.vendorID, id.device = p.deviceID, id.driver = p.driverVersion;
        id.layout[0] = kTextures, id.layout[1] = kSamplers, id.layout[2] = kStorage;
        binary_seed = ::Gpu::PieceHash::DriverKey(&id, sizeof(id));
    }
    ClearState();
    const auto fp = QueueFamilies(pd);
    copy_family = CopyFamily(fp);  // CreateDevice asks for the copy engine's queues
    VkCommandPoolCreateInfo pci{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO, nullptr, VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT, family};
    vkCreateCommandPool(dev, &pci, nullptr, &cmd_pool);
    if (copy_family != ~0u) pci.queueFamilyIndex = copy_family, vkCreateCommandPool(dev, &pci, nullptr, &copy_pool), pci.queueFamilyIndex = family;
    VkCommandBufferAllocateInfo cai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, cmd_pool, VK_COMMAND_BUFFER_LEVEL_PRIMARY, 1};
    VkFenceCreateInfo fci{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};
    for (VkCommandBuffer* c : {&primary, &copy_cmd, &flight.primary, &flight.copy_cmd}) vkAllocateCommandBuffers(dev, &cai, c);
    if (copy_pool) cai.commandPool = copy_pool;
    for (VkCommandBuffer* c : {&xfer_cmd, &flight.xfer_cmd, &send_cmd, &flight.send_cmd, &rb_cmd, &flight.rb_cmd}) vkAllocateCommandBuffers(dev, &cai, c);
    vkCreateFence(dev, &fci, nullptr, &fence), vkCreateFence(dev, &fci, nullptr, &flight.fence);
    const VkSemaphoreCreateInfo semi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO};
    for (VkSemaphore* s : {&copied, &flight.copied, &rendered, &flight.rendered, &bound_sem, &flight.bound_sem}) vkCreateSemaphore(dev, &semi, nullptr, s);
    const VkSemaphoreTypeCreateInfo tci{VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, nullptr, VK_SEMAPHORE_TYPE_TIMELINE, 0};
    const VkSemaphoreCreateInfo tsemi{VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, &tci};
    if (vkCreateSemaphore(dev, &tsemi, nullptr, &timeline) == VK_SUCCESS)
        retire_waiter = std::jthread([this](const std::stop_token& stop) { RetireWaitLoop(stop); });
    else
        timeline = VK_NULL_HANDLE;
    if (copy_family != ~0u) {
        vkGetDeviceQueue(dev, copy_family, 0, &xfer);
        if (fp[copy_family].queueCount > 1 && !apu_paths) vkGetDeviceQueue(dev, copy_family, 1, &rbq);
    } else if (fp[family].queueCount > 1 && !upload_on_main) {
        vkGetDeviceQueue(dev, family, 1, &xfer);
    } else {
        xfer = queue, xfer_lock = queue_lock;
    }
    // Recording threads, the submitting one included (Cpu::plan; 1: serial recording).
    recorders.resize(Gow3::Cpu::plan.recorders);
    pci.flags = VK_COMMAND_POOL_CREATE_TRANSIENT_BIT;
    for (auto& w : recorders)
        for (auto& p : w.pool) vkCreateCommandPool(dev, &pci, nullptr, &p);
    for (u32 k = 0; k + 1 < recorders.size(); ++k)
        threads.emplace_back([this, k] {
#ifdef _WIN32
            SetThreadDescription(GetCurrentThread(), std::format(L"GOW3 recorder {}", k).c_str());
#else
            Common::SetCurrentThreadName(std::format("GOW3 recorder {}", k).c_str());
#endif
            Gow3::Cpu::Place(Gow3::Cpu::Role::Recorder, k);
            Gow3::CpuProbe::Register(2 + k);  // TEMP
            for (u64 seen = 0;;) {
                {
                    std::unique_lock lock(pool_lock);
                    pool_cv.wait(lock, [&] { return pool_stop || pool_gen != seen; });
                    if (pool_stop) return;
                    seen = pool_gen;
                }
                RenderProbe::Bind(k);
                (*pool_job)(k);
                std::scoped_lock lock(pool_lock);
                if (--pool_busy == 0) pool_cv.notify_all();
            }
        });
    {
        VkPhysicalDeviceProperties pp;
        vkGetPhysicalDeviceProperties(pd, &pp);
        tick_ms = pp.limits.timestampPeriod * 1e-6, lod_bias_max = pp.limits.maxSamplerLodBias;
    }
    // Allow GoWscope to request timestamps without enabling the other debug collectors.
    const char* timestamps = std::getenv("GOW3_GPU_TIMESTAMPS");
    if (Gow3::DebugEnabled() || (timestamps && std::strcmp(timestamps, "1") == 0)) {
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 2 * kProfQueries};
        vkCreateQueryPool(dev, &qi, nullptr, &prof_pool);
        prof_rec.resize(kProfQueries / 2), flight.prof_rec.resize(kProfQueries / 2);
        const char* e = DebugOption("GOW3_GPU_PROF");
        Gow3::LiveGpuProf::SetLevel(e ? std::atoi(e) : DebugLevel() >= 2 ? 1 : 0);
    }
    GOW3_DIAG {  // per frame slot GPU timestamps of the copy engine, upload and render work
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_TIMESTAMP, 12};
        vkCreateQueryPool(dev, &qi, nullptr, &temp_qp);
        vkResetQueryPool(dev, temp_qp, 0, 12);
    }
    const VkQueryPoolCreateInfo oqi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_OCCLUSION, kQueries};
    for (auto& qp : query_pool) vkCreateQueryPool(dev, &oqi, nullptr, &qp), vkResetQueryPool(dev, qp, 0, kQueries);
    cond = MakeBuffer(2 * kQueries * 4, VK_BUFFER_USAGE_CONDITIONAL_RENDERING_BIT_EXT | VK_BUFFER_USAGE_TRANSFER_DST_BIT, false, "cond");
    if (!cond.buf) return error = "occlusion query buffer allocation failed", false;

    if (!SetupMirror(error)) return false;
    if (!SetupTables()) return error = "draw table buffer allocation failed", false;
    if (!SetupTextures()) return error = "dummy texture allocation failed", false;
    VkPushConstantRange pcr{VK_SHADER_STAGE_ALL, 0, sizeof(Push)};
    const VkDescriptorSetLayout layouts[2]{set_layout, table_layout};
    VkPipelineLayoutCreateInfo plci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO, nullptr, 0, 2, layouts, 1, &pcr};
    if (const VkResult e = vkCreatePipelineLayout(dev, &plci, nullptr, &layout); e != VK_SUCCESS) Report(std::format("vkCreatePipelineLayout {}", (int)e));
    if (caps.path != ShaderPath::Objects) {
        LoadPipelineCache();
    }
    if (caps.path == ShaderPath::Gpl) SetupGplGlobals();
    if (!SetupClearRect(error)) return false;
    GOW3_DIAG TempDeviceReport(fp);
    ShaderCache::Instance().SetPrepare([this](u64 key, u64 binary, u32 stage) { return Prepare(key, binary, stage); });
    if (ShaderCache::Instance().Enabled() && ShaderCache::Instance().Kind() == CacheKind::Aot) AotBuild();  // the game waits for the build
    if (caps.path != ShaderPath::Objects && ShaderCache::Instance().Enabled()) {
        ShaderCache::Instance().SetWarmPipelines([this] { WarmPipelines(); });
        ShaderCache::Instance().SetPipelineCacheFlusher([this](bool exit) {
            if (!exit) return;  // the flushes in play leave the pipeline cache alone
            SavePipelineCache();
            TempPlWrite();  // TEMP: the exit's flush
        });
    }
    return true;
}

Renderer::Renderer() : d(std::make_unique<Impl>()) {}
void Renderer::Impl::RetireWaitLoop(const std::stop_token& stop) {
#ifdef _WIN32
    SetThreadDescription(GetCurrentThread(), L"GOW3 retire");
#else
    Common::SetCurrentThreadName("GOW3 retire");
#endif
    u64 done = 0;
    while (!stop.stop_requested()) {
        u64 target = 0;
        {
            std::unique_lock lk(retire_lock);
            retire_cv.wait(lk, stop, [&] { return retire_target > done; });
            if (stop.stop_requested()) return;
            target = retire_target;
        }
        const VkSemaphoreWaitInfo wi{VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, nullptr, 0, 1, &timeline, &target};
        const VkResult wr = vkWaitSemaphores(dev, &wi, 50'000'000);
        if (wr == VK_TIMEOUT) continue;
        done = target;
        if (wr == VK_SUCCESS) PublishFlight(target);
        std::function<void()> notify;
        {
            std::scoped_lock lk(retire_lock);
            notify = fence_ready;
        }
        if (notify) notify();
        if (wr < 0) return;  // VK_ERROR_DEVICE_LOST: wakeup lets Retired() report on the GPU thread
    }
}
Renderer::~Renderer() {
    if (!d->dev) return;
    if (d->retire_waiter.joinable()) {
        d->retire_waiter.request_stop();
        d->retire_cv.notify_all();
        d->retire_waiter.join();
    }
    if (auto cb = std::exchange(d->flight.on_retired, {})) cb();
    {
        std::scoped_lock lock(d->pool_lock);
        d->pool_stop = true;
    }
    d->pool_cv.notify_all();
    for (auto& t : d->threads) t.join();
    d->WaitDeviceIdle();
    for (int k = 0; k < 3; ++k) {  // the evicted textures not destroyed yet
        if (d->reaping.valid()) d->reaping.wait();
        d->Reap();
    }
    for (auto& w : d->recorders)
        for (auto p : w.pool) vkDestroyCommandPool(d->dev, p, nullptr);
    d->StopCompilers();
    ShaderCache::Instance().ClearRendererCallbacks();
    if (d->caps.path != ShaderPath::Objects) d->SavePipelineCache();
    ShaderCache::Instance().Finish();
    Recipes::Instance().Report();
    for (auto& [k, f] : d->compiling_pipelines) (void)f.get();
    d->compiling_pipelines.clear();
    for (auto& [k, f] : d->compiling) {
        const ShaderRef r = f.get().Ref(k);
        auto it = d->shaders.find(k);
        if (it == d->shaders.end() || it->second != r) d->DestroyShaderRef(r);
    }
    for (auto& [k, s] : d->shaders) d->DestroyShaderRef(s);
    for (auto& [k, s] : d->rect_gs) d->DestroyShaderRef(s);
    d->DestroyShaderRef(d->clear_rect_ref);
    for (auto& [k, p] : d->pipelines) {
        if (p.main) vkDestroyPipeline(d->dev, p.main, nullptr);
        if (p.square) vkDestroyPipeline(d->dev, p.square, nullptr);
    }
    for (auto p : d->gpl_vi)
        if (p) vkDestroyPipeline(d->dev, p, nullptr);
    for (auto& [k, p] : d->gpl_prerast)
        if (p) vkDestroyPipeline(d->dev, p, nullptr);
    for (auto& [k, p] : d->gpl_frag_msaa)
        if (p) vkDestroyPipeline(d->dev, p, nullptr);
    for (auto& [k, p] : d->gpl_foi)
        if (p) vkDestroyPipeline(d->dev, p, nullptr);
    if (d->q_stat) vkDestroyQueryPool(d->dev, d->q_stat, nullptr), vkDestroyQueryPool(d->dev, d->q_occ, nullptr);
    d->DestroySmaa();
    d->DestroyRcas();
    d->DestroyFx();
    d->DestroyDlaa();
    d->DestroyDisplayTargets();
    d->DestroyTextures();
    for (int k = 0; k < 2; ++k, d->SwapFrame()) {
        for (auto* v : {&d->stage, &d->stage_dev, &d->frame_temp})
            for (auto& b : *v) d->FreeBuffer(b);
        d->FreeBuffer(d->tables_host), d->FreeBuffer(d->tables), d->FreeBuffer(d->rb), d->FreeBuffer(d->rb_dev), d->FreeBuffer(d->scratch);
        vkDestroyFence(d->dev, d->fence, nullptr), vkDestroySemaphore(d->dev, d->copied, nullptr), vkDestroySemaphore(d->dev, d->rendered, nullptr),
            vkDestroySemaphore(d->dev, d->bound_sem, nullptr);
    }
    if (d->timeline) vkDestroySemaphore(d->dev, d->timeline, nullptr);
    if (d->copy_pool) vkDestroyCommandPool(d->dev, d->copy_pool, nullptr);
    for (auto* b : {&d->probe_buf, &d->vertex_probe, &d->index_probe, &d->probe_scratch}) d->FreeBuffer(*b);
    for (auto& b : d->probe_old_bufs) d->FreeBuffer(b);
    d->probe_old_bufs.clear();
    if (d->probe_hash_cs && d->DestroyShader) d->DestroyShader(d->dev, d->probe_hash_cs, nullptr);
    if (d->probe_hash_pl) vkDestroyPipeline(d->dev, d->probe_hash_pl, nullptr);
    if (d->index_probe_vs && d->DestroyShader) d->DestroyShader(d->dev, d->index_probe_vs, nullptr);
    if (d->index_probe_mod) vkDestroyShaderModule(d->dev, d->index_probe_mod, nullptr);
    for (auto& [k, p] : d->index_probe_pls)
        if (p) vkDestroyPipeline(d->dev, p, nullptr);
    d->DestroyMirror();
    if (d->pipeline_cache) vkDestroyPipelineCache(d->dev, d->pipeline_cache, nullptr);
    vkDestroyPipelineLayout(d->dev, d->layout, nullptr);
    if (d->prof_pool) vkDestroyQueryPool(d->dev, d->prof_pool, nullptr);
    if (d->temp_qp) vkDestroyQueryPool(d->dev, d->temp_qp, nullptr);
    for (auto qp : d->query_pool)
        if (qp) vkDestroyQueryPool(d->dev, qp, nullptr);
    d->FreeBuffer(d->cond);
    vkDestroyCommandPool(d->dev, d->cmd_pool, nullptr);
    if (!d->owned) return;
    vkDestroyDevice(d->dev, nullptr);
    if (d->messenger) ((PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(d->inst, "vkDestroyDebugUtilsMessengerEXT"))(d->inst, d->messenger, nullptr);
    vkDestroyInstance(d->inst, nullptr);
}

bool Renderer::Init(const External& e, std::string& error) {
    d->owned = false;
    d->inst = e.instance, d->pd = e.physical, d->dev = e.device, d->queue = e.queue, d->family = e.family, d->queue_lock = e.queue_lock;
    d->presentation = e.presentation && e.presentation->queue ? e.presentation : nullptr;
    d->amd_depth_2x = e.amd_depth_2x ? *e.amd_depth_2x : AmdDepth2x{};
    return d->Setup(error, e.presentation && e.presentation->upload_on_main);
}
void Renderer::SetTracker(std::function<bool(std::uint64_t, std::uint64_t)> track) { d->track = std::move(track); }
void Renderer::SetReadObserver(void (*observe)(std::uint64_t, std::uint64_t)) { d->read_observer = observe; }
void Renderer::SetReadback(std::function<std::uint64_t(std::uint64_t, const void*, std::uint64_t)> readback) { d->readback = std::move(readback); }
void Renderer::SetQueries(std::uint64_t lo, std::uint64_t hi) { d->query_lo = lo, d->query_hi = hi; }
void Renderer::SetAnisotropy(unsigned level) {
    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(d->pd, &properties);
    d->anisotropy = std::min(float(level), properties.limits.maxSamplerAnisotropy);
}
void Renderer::SetMotionBlurFrameTime(float seconds) {
    d->motion_blur_rate = seconds >= 0.00001f && std::isfinite(seconds) ? std::max(1.f, 1.f / (59.94f * seconds)) : 1.f;
}
const std::vector<const std::uint32_t*>* Renderer::Effects() const { return d->effects_whole ? &d->effects : nullptr; }
Stats& Renderer::GetStats() {
    GOW3_DIAG {
        constexpr float mb = 1.f / (1 << 20);
        auto& s = d->stats;
        {
            std::scoped_lock lock(d->image_lock);
            s.vram_mb[1] = float(d->image_blocks.size() * d->image_block_size) * mb, s.vram_mb[2] = float(d->image_free[0] + d->image_free[1]) * mb;
            s.vram_mb[5] = float(std::count_if(d->image_blocks.begin(), d->image_blocks.end(), [](auto& b) { return b.lasting; }) * d->image_block_size) * mb;
            s.vram_mb[6] = float(std::count_if(d->image_blocks.begin(), d->image_blocks.end(), [](auto& b) { return b.draining; }) * d->image_block_size) * mb;
        }
        s.vram_mb[0] = float(d->mirror_chunks.load(std::memory_order_relaxed)) * mb;
        s.vram_mb[3] = float(d->dedicated_images.load(std::memory_order_relaxed)) * mb;
        s.vram_mb[4] = float(d->device_buffers.load(std::memory_order_relaxed)) * mb;
        s.vram_mb[7] = float(d->host_buffers.load(std::memory_order_relaxed)) * mb;
        s.vram_textures = u32(d->textures.size());
    }
    return d->stats;
}

// ---- Occlusion queries and predication ----

// One end of an occlusion query the CPU reads, outside any rendering pass (both ends then sit in one command buffer and
// no pass instance); Submit hands the counts on.
void Renderer::Impl::Query(u64 a) {
    FlushStores();
    EndRendering(false);
    if (!(a & 8) && !query_open && query_blocks.size() < kRays) {
        if (caps.reset_cmd_after_depth && cmd_had_depth) RotateCmdBuffer();
        vkCmdBeginQuery(cmd, query_pool[slot], (u32)query_blocks.size(), VK_QUERY_CONTROL_PRECISE_BIT), query_blocks.push_back(a), query_open = true;
    } else if (a & 8 && query_open) {
        vkCmdEndQuery(cmd, query_pool[slot], (u32)query_blocks.size() - 1), query_open = false;
    }
}

// A mesh query's dump. The begin numbers it in walk order (the walk maps its block to it) and leaves it to the next draw,
// which begins it inside its pass; the end, where `record` (this thread records the range it lies in), closes it, or
// ends an empty one when no draw began it: the copy waits for every query it covers.
void Renderer::Impl::MeshQuery(const u32* b, bool record) {
    const u64 a = ((u64)b[1] | (u64)(b[2] & 0xFFFF) << 32) & ~7ull;
    if (!(a & 8)) {
        query_next = query_seq < kQueries ? query_seq++ : ~0u;
        if (!in_worker && query_next != ~0u) mesh[a] = query_next;
        return;
    }
    if (record && query_next != ~0u && query_on == ~0u) BeginMeshQuery();
    if (record) EndQuery();
    query_next = ~0u;
}

// The walk, at a draw: when it is predicated on a query `cond` lacks, the queries numbered since the last copy go there
// first (CopyQueries, before it in its command buffer), up to one still open: the copy would wait for its end forever.
std::pair<u32, u32> Renderer::Impl::CopyRange() {
    const auto q = pred ? mesh.find(pred) : mesh.end();
    const u32 end = std::min(query_next, query_seq);
    return q == mesh.end() || q->second < mesh_copied || q->second >= end ? std::pair<u32, u32>{} : std::pair{std::exchange(mesh_copied, end), end};
}
void Renderer::Impl::CopyQueries(std::pair<u32, u32> range) {
    EndRendering(false);
    if (block_now) block_now->started = true;  // its first command is no rendering begin
    vkCmdCopyQueryPoolResults(cmd, query_pool[slot], range.first, range.second - range.first, cond.buf, (slot * kQueries + range.first) * 4ull, 4,
                              VK_QUERY_RESULT_WAIT_BIT);
    StageBarrier(cmd, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                 VK_PIPELINE_STAGE_2_CONDITIONAL_RENDERING_BIT_EXT, VK_ACCESS_2_CONDITIONAL_RENDERING_READ_BIT_EXT);
}

void Renderer::Impl::ApplyConstPatches(std::span<const ConstPatch> a, u64 a_off, std::span<const ConstPatch> b, u64 b_off) {
    if (a.empty() && b.empty()) return;
    EndRendering();
    static thread_local std::vector<VkBufferCopy> copies;
    copies.clear();
    for (const ConstPatch& p : a) BindPages(p.addr, p.addr + p.size), copies.push_back({p.addr, a_off + p.table_off, p.size});
    for (const ConstPatch& p : b) BindPages(p.addr, p.addr + p.size), copies.push_back({p.addr, b_off + p.table_off, p.size});
    vkCmdCopyBuffer(cmd, mirror, tables.buf, (u32)copies.size(), copies.data());
    Barrier(cmd);
}

// ---- Draw and dispatch recording ----

void Renderer::Impl::Draw(u32 op, const u32* b, const CpuRead& cpu) {
    RenderProbe::DrawScope draw_time;
    const FxGrab grab = fx_grab;
    fx_grab.dst = 0;
    FlushStores();
    const u32 prim = uc[0x242], color_control = ctx[0x202], mode = color_control >> 4 & 7, depth_control = ctx[0x200];
    if (stats.trace)
        stats.trace_lines.push_back(std::format("op {:x} prim {:x} n {} mode {} cb0 {:x} pitch {:x} slice {:x} view {:x} info {:x} attr {:x} col_fmt {:x} "
                                          "mask {:x} z {:x} zinfo {:x} zsize {:x} dc {:x} vte {:x} vp {} {} {} {} {} {} scr {:x} {:x} gen {:x} {:x} "
                                          "vps {:x} {:x} win {:x} {:x} {:x} clip {:x} su {:x} sinfo {:x} sctl {:x} sref {:x} {:x} rc {:x} blend {:x} "
                                          "bc {} {} {} {} a2m {:x} vs {:x} ps {:x} pm4 {:x}",
                                          op, prim, op == 0x2D ? b[0] : op == 0x27 ? b[3] : b[2], mode, ctx[0x318], ctx[0x319], ctx[0x31A], ctx[0x31B],
                                          ctx[0x31C], ctx[0x31D], ctx[0x1C5], ctx[0x08E], ctx[0x014], ctx[0x010], ctx[0x016], depth_control, ctx[0x206],
                                          F(ctx[0x10F]), F(ctx[0x110]), F(ctx[0x111]), F(ctx[0x112]), F(ctx[0x113]), F(ctx[0x114]), ctx[0x00C], ctx[0x00D],
                                          ctx[0x090], ctx[0x091], ctx[0x094], ctx[0x095], ctx[0x080], ctx[0x081], ctx[0x082], ctx[0x204], ctx[0x205],
                                          ctx[0x011], ctx[0x10B], ctx[0x10C], ctx[0x10D], ctx[0x000], ctx[0x1E0], F(ctx[0x105]), F(ctx[0x106]),
                                          F(ctx[0x107]), F(ctx[0x108]), ctx[0x2DC],
                                          (u64)(sh[0x48] | (u64)sh[0x49] << 32) << 8, (u64)(sh[0x08] | (u64)sh[0x09] << 32) << 8,
                                          (u64)(uintptr_t)(b - 1)));
    if (draw_seq++ > stats.stop) return;
    draw_vs_addr = (u64)(sh[0x48] | (u64)sh[0x49] << 32) << 8;
    draw_ps_addr = (u64)(sh[0x08] | (u64)sh[0x09] << 32) << 8;
    draw_rts.clear();
    if (mode > 1) return Count(stats.skipped), Note(std::format("CB_COLOR_CONTROL mode {} skipped", mode));
    const bool rect = prim == 0x11, rect_vs = RectVs(op, b, cpu);
    VkPrimitiveTopology topo;
    switch (prim) {
    case 1: topo = VK_PRIMITIVE_TOPOLOGY_POINT_LIST; break;
    case 2: topo = VK_PRIMITIVE_TOPOLOGY_LINE_LIST; break;
    case 3: topo = VK_PRIMITIVE_TOPOLOGY_LINE_STRIP; break;
    case 4: topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
    case 0x11: topo = rect_vs ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST; break;
    case 5: topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_FAN; break;
    case 6: topo = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP; break;
    default: return Count(stats.skipped), Note(std::format("primitive type {:#x} skipped", prim));
    }

    // Attachments.
    const Target* color[8]{};
    VkImageView color_view[8]{};
    u32 rw = ~0u, rh = ~0u, col_format = ctx[0x1C5], target_mask = ctx[0x08E], color_count = 0;
    // DLSS SR: the scene resolve draw itself never redirects (its guest image is the DLSS input). On this thread
    // only: workers rely on the walk's resolve state.
    bool resolve_ps = false;
    if (sr_possible && !block_now && draw_ps_addr) {
        auto [it, fresh] = orb_hash_cache.try_emplace(draw_ps_addr, 0);
        if (fresh) it->second = OrbShaderHash(draw_ps_addr, cpu);
        resolve_ps = IsSceneResolve(it->second);
    }
    for (u32 k = 0; k < 8 && mode == 1; ++k) {
        const u32* cb = &ctx[0x318 + k * 15];
        const VkFormat fmt = ColorFormat(cb[4]);
        if (!cb[0] || fmt == VK_FORMAT_UNDEFINED || !(col_format >> (4 * k) & 0xF) || !(target_mask >> (4 * k) & 0xF)) continue;
        const u32 pitch = ((cb[1] & 0x7FF) + 1) * 8, ph = ((cb[2] & 0x3FFFFF) + 1) * 64 / pitch;
        color[k] = GetTarget((u64)cb[0] << 8, pitch, ph, fmt, false, false, cb_extent[k], 1u << (cb[5] >> 12 & 7), cb[5] & 0x1F);  // ATTRIB NUM_SAMPLES, TILE_MODE_INDEX
        if (!color[k]) return Count(stats.skipped), Note("render target allocation failed");
        // Written only when it changes: the target is shared by every recording thread.
        if (const bool bgra = AmdGpu::MrtSwizzle(cb[4] >> 11 & 3, AmdGpu::DataFormat(cb[4] >> 2 & 0x1F)).Map(0) == 2;
            std::atomic_ref(color[k]->bgra).load(std::memory_order_relaxed) != bgra)
            std::atomic_ref(color[k]->bgra).store(bgra, std::memory_order_relaxed);
        if (color[k] == dlaa.rotating_scene && !in_worker) color[k] = &dlaa.output;
        // DLSS SR: a redirected flip buffer's draw renders into its display target.
        if (sr_possible && !color[k]->depth && color[k]->samples == 1) {
            const Target* disp = nullptr;
            if (!resolve_ps && SrActive(color[k]->w, color[k]->h)) {
                bool make = false;  // the first draw to a presented flip buffer without its display target yet
                disp = Redirected(color[k]->base, &make);
                if (make) disp = DisplayTarget(*color[k]);
            }
            if (disp) {
                std::atomic_ref(disp->rendered).store(frame, std::memory_order_relaxed);
                color[k] = disp;
            } else if (!resolve_ps && RedirectedRead(color[k]->base)) {
                if (!block_now) {
                    if (dlaa.mb_src_base == color[k]->base) dlaa.mb_src_base = 0;
                    if (dlaa.mb_out_base == color[k]->base) dlaa.mb_out_base = 0;
                }
                RedirectChanged();  // guest image written over a stale display target: drop it from read redirects
            }
        }
        color_view[k] = fmt == color[k]->fmt ? color[k]->t.view : TargetAttachment(*color[k], fmt);
        rw = std::min(rw, color[k]->w), rh = std::min(rh, color[k]->h), color_count = k + 1;
    }
    u32 samples = 0;
    // DB_DEPTH_CONTROL: STENCIL_ENABLE 0, Z_ENABLE 1, Z_WRITE_ENABLE 2, DEPTH_BOUNDS_ENABLE 3, ZFUNC 4-6.
    const bool z_test = depth_control >> 1 & 1, z_write = depth_control >> 2 & 1, stencil = depth_control & 1, z_bounds = caps.depth_bounds && (depth_control >> 3 & 1);
    const u32 z_fmt = ctx[0x010] & 3, s_fmt = ctx[0x011] & 1;
    const Target* depth = nullptr;
    const Target* clear_apart = nullptr;  // depth cleared in its own pass: its sample count differs from the color's
    // DB_RENDER_CONTROL depth/stencil clear: the clear value lands under the draw; color is still written by the PS.
    const bool db_clear = ctx[0x000] & 3;
    if (db_clear || z_write) fx_depth.source = VK_NULL_HANDLE;
    const u32 st_ctl = ctx[0x10B], st_ref_f = ctx[0x10C], st_ref_b = (depth_control >> 7 & 1) ? ctx[0x10D] : st_ref_f;
    const u32 st_fn_f = depth_control >> 8 & 7, st_fn_b = (depth_control >> 7 & 1) ? (depth_control >> 20 & 7) : st_fn_f;
    const auto st_op_writes = [](u32 fn, u32 op_fail, u32 op_zpass, u32 op_zfail, u32 wmask) {
        return (wmask & 0xFF) != 0 && ((fn != 7 && op_fail != 0) || (fn != 0 && (op_zpass != 0 || op_zfail != 0)));
    };
    const bool st_can_reject = stencil && s_fmt && (st_fn_f != 7 || ((depth_control >> 7 & 1) && st_fn_b != 7));
    const bool st_can_write = stencil && s_fmt &&
                              (st_op_writes(st_fn_f, st_ctl & 0xF, st_ctl >> 4 & 0xF, st_ctl >> 8 & 0xF, st_ref_f >> 16) ||
                               ((depth_control >> 7 & 1) && st_op_writes(st_fn_b, st_ctl >> 12 & 0xF, st_ctl >> 16 & 0xF, st_ctl >> 20 & 0xF, st_ref_b >> 16)));
    const bool stencil_eff = caps.path == ShaderPath::Objects ? stencil : (st_can_reject || st_can_write);
    const bool z_effect = (z_test && (depth_control >> 4 & 7) != 7) || z_write || stencil_eff || z_bounds;  // test ALWAYS: no test
    for (const Target* t : color)
        if (t && (samples = samples ? samples : t->samples) != t->samples) return Count(stats.skipped), Note("color targets with mixed sample counts skipped");
    if (z_fmt && (z_effect || db_clear)) {
        const u32 size = ctx[0x016], w = ((size & 0x7FF) + 1) * 8, h = ((size >> 11 & 0x7FF) + 1) * 8;
        const VkFormat fmt = z_fmt == 1 ? VK_FORMAT_D16_UNORM : s_fmt ? VK_FORMAT_D32_SFLOAT_S8_UINT : VK_FORMAT_D32_SFLOAT;
        depth = GetTarget((u64)ctx[0x014] << 8, w, h, fmt, true, s_fmt, db_extent, 1u << (ctx[0x010] >> 2 & 3), ctx[0x010] >> 20 & 7);  // Z_INFO NUM_SAMPLES, TILE_MODE_INDEX
        if (!depth) return Count(stats.skipped), Note("depth target allocation failed");
        if (samples && (depth->samples != samples || (!z_effect && db_clear && (depth->w < rw || depth->h < rh)))) {
            if (depth->samples != samples && z_effect) return Count(stats.skipped), Note("color/depth sample counts differ, skipped");
            clear_apart = depth, depth = nullptr;
        } else {
            rw = std::min(rw, depth->w), rh = std::min(rh, depth->h), samples = depth->samples;
        }
    }
    if (rw == ~0u) return Count(stats.skipped), Note("draw without attachments skipped");
    const Target* scale_eff = nullptr;  // the display target this draw rasterizes against (color[0] first)
    if (sr_possible)
        for (const Target* t : color)
            if (t && t->display) { scale_eff = t; break; }
    // A display target is at output size while guest depth and leftover secondary color targets (e.g. cb1 on col_fmt 44
    // UI/fade/HUD draws) are at render size: drop smaller non-display color attachments and test an output-size depth
    // twin, else the render area would clip the draw to the top-left render-size rectangle.
    const auto fit_display = [&](const Target* disp) {
        bool dropped = false;
        for (u32 k = 0; k < 8; ++k)
            if (color[k] && !color[k]->display && (color[k]->w < disp->w || color[k]->h < disp->h))
                color[k] = nullptr, color_view[k] = VK_NULL_HANDLE, dropped = true;
        if (dropped) {
            rw = rh = ~0u, color_count = 0;
            for (u32 k = 0; k < 8; ++k)
                if (color[k]) rw = std::min(rw, color[k]->w), rh = std::min(rh, color[k]->h), color_count = k + 1;
            if (depth) rw = std::min(rw, depth->w), rh = std::min(rh, depth->h);
        }
        if (!depth || depth->display || (depth->w >= disp->w && depth->h >= disp->h)) return;
        if (DisplayDepth* dd = (z_effect || db_clear) ? DisplayDepthFor(*depth, *disp) : nullptr) {
            Target& z = dd->t;
            if (std::atomic_ref(dd->synced).exchange(frame) != frame) {
                EndRendering(), Barrier(cmd);  // the guest depth's writes before the blit
                const VkImageAspectFlags aspect = VK_IMAGE_ASPECT_DEPTH_BIT | (z.stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
                const u32 sw = std::min(depth->w, disp->pitch), sh_ = std::min(depth->h, disp->height);
                const int dw = int(std::lround(double(sw) * z.w / z.pitch)), dh = int(std::lround(double(sh_) * z.h / z.height));
                const VkImageBlit blit{{aspect, 0, 0, 1}, {{0, 0, 0}, {int(sw), int(sh_), 1}}, {aspect, 0, 0, 1},
                                       {{0, 0, 0}, {std::min(dw, int(z.w)), std::min(dh, int(z.h)), 1}}};
                TempLabel(cmd, "SR display depth");
                vkCmdBlitImage(cmd, depth->t.img, VK_IMAGE_LAYOUT_GENERAL, z.t.img, VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_NEAREST);
                TempLabelEnd(cmd);
                Barrier(cmd), Add(hz.w, z.t.img);
            }
            depth = &z, rw = rh = ~0u;
            for (const Target* t : color)
                if (t) rw = std::min(rw, t->w), rh = std::min(rh, t->h);
            rw = std::min(rw, z.w), rh = std::min(rh, z.h);
            return;
        }
        if (z_effect) Note("SR: a draw into the display target loses its render-size depth test");
        if (db_clear) clear_apart = depth;
        depth = nullptr, rw = rh = ~0u;
        for (const Target* t : color)
            if (t) rw = std::min(rw, t->w), rh = std::min(rh, t->h);
    };
    if (scale_eff) fit_display(scale_eff);
    if (sr_possible) sr_stamp = draw_seq, sr_suppress = color_count == 0;  // depth-only draws (shadow/depth passes) take no scene bias (SrBiasNow)

    // Restrict early tests to shaders without guest side effects, depth exports or dynamic discard.
    const u64 ps_addr = draw_ps_addr;
    const u32 bc0 = ctx[0x1E0], info0 = ctx[0x31C], mask0 = color[0] ? AmdGpu::MrtSwizzle(info0 >> 11 & 3, AmdGpu::DataFormat(info0 >> 2 & 0x1F)).ApplyMask(target_mask & 15) : 0;
    const bool sep0 = bc0 >> 29 & 1;
    const u32 as0 = sep0 ? bc0 >> 16 & 31 : bc0 & 31, af0 = sep0 ? bc0 >> 21 & 7 : bc0 >> 5 & 7, ad0 = sep0 ? bc0 >> 24 & 31 : bc0 >> 8 & 31;
    u32 blend_mode = 0, blend_element = 0;
    if (blend_interlock && ps_addr && mode == 1 && color[0] && ColorFormat(info0) == VK_FORMAT_R8G8B8A8_SRGB &&
        (color[0]->t.usage & VK_IMAGE_USAGE_STORAGE_BIT) && mask0 == 8 && (bc0 >> 30 & 1) && (af0 == 2 || af0 == 3) &&
        (as0 == 2 || as0 == 4) && (ad0 == 8 || ad0 == 6) && samples <= 32 && !z_write && !stencil && !db_clear &&
        !(ctx[0x2DC] & 1) && !(ctx[0x203] & 0x41) && !((ctx[0x1B4] ? ctx[0x1B4] : ctx[0x1B3]) & (1u << 14)) &&
        query_next == ~0u && query_on == ~0u && !query_open &&
        std::none_of(color + 1, color + 8, [](const Target* t) { return t != nullptr; })) {
        const u32 layout = ctx[0x1B4] ? ctx[0x1B4] : ctx[0x1B3];
        ProgMemo& pm = RefreshProgMemo(Gcn::Stage::Pixel, ps_addr, cpu);
        const u64 bkey = (u64)sh[0x0B] << 8 | (layout & 0xFF);
        if (pm.blend_key != bkey && !pm.code.empty() && pm.code.size_bytes() < (1u << 20))
            pm.blend_safe = BlendShaderSafe(pm.code, pm.hash, sh[0x0B], layout), pm.blend_key = bkey;
        if (!pm.code.empty() && pm.code.size_bytes() < (1u << 20) && pm.blend_safe) {
            blend_element = TargetBlendElement(*color[0]);
            if (blend_element) blend_mode = samples | (af0 == 3 ? 0x100u : 0u);
        }
    }

    const Target* clear_z = clear_apart ? clear_apart : depth;
    VkImageAspectFlags clear_pending = clear_z ? (ctx[0x000] & 1 ? VK_IMAGE_ASPECT_DEPTH_BIT : 0u) |
                                               (ctx[0x000] & 2 && clear_z->stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0u) : 0;
    bool full_depth_clear = false;
    bool color_clear_pending = false;
    VkClearColorValue clear_color{};
    auto depth_attachments = [&](const Target* z, VkImageAspectFlags clear) {
        std::array<VkRenderingAttachmentInfo, 2> a{};
        for (u32 k = 0; k < a.size(); ++k) {
            a[k].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            if (z) a[k].imageView = z->t.view, a[k].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            a[k].loadOp = clear & (VK_IMAGE_ASPECT_DEPTH_BIT << k) ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
            a[k].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            a[k].clearValue.depthStencil = {F(ctx[0x00B]), ctx[0x00A] & 0xFF};
        }
        return a;
    };
    // Called once the draw's textures are resolved: a texture uploaded again mid-frame ends the rendering first.
    size_t vs_rts = 0;  // the first of `draw_rts` are the vertex shader's
    auto use = [&] {  // the targets this draw samples and stores to
        for (size_t k = 0; k < draw_rts.size(); ++k) {
            const auto [img, store] = draw_rts[k];
            if (Add(hz.r, img); store) Add(pass_w, img);
            if (!hz.fenced) Add(hz.in_r, img);
            if (k < vs_rts && !hz.wide) Add(hz.vs_in, img);
        }
    };
    // Its vertex shader samples a target written before a barrier that left the vertex stages out (`all`: or since the
    // last barrier, or stores to one).
    auto vs_pending = [&](bool all) {
        return std::any_of(draw_rts.begin(), draw_rts.begin() + vs_rts, [&](auto& u) { return In(hz.wv, u.first) || (all && (u.second || In(hz.w, u.first))); });
    };
    const FxRun* fx = nullptr;
    auto begin = [&] {
        const bool same = rendering && std::equal(color_view, color_view + 8, bound_color) && depth == bound_depth &&
                          (fx ? fx_run.Matches(*fx) : !fx_run.resolve);
        // A full barrier only where this draw depends on the passes since the last one: it samples a target they
        // wrote, or stores to one they sampled; a target they sampled or rendered to only needs the attachment barrier.
        // The open pass counts too: the tonemap samples the scene the bloom draw before it added to (tile-sized stale
        // squares in the bloom without the barrier).
        auto conflict = [&] {
            return vs_pending(false) || std::any_of(draw_rts.begin(), draw_rts.end(), [&](auto& u) {
                       return In(hz.w, u.first) || (u.second ? !In(pass_w, u.first) && In(hz.r, u.first) : In(pass_w, u.first));
                   });
        };
        if (same && !conflict()) return use();
        EndRendering(false);
        if (caps.reset_cmd_after_depth && !depth && cmd_had_depth && !query_open) RotateCmdBuffer();
        bool raw = conflict(), war = false, waw = false;
        for (const Target* t : color)
            if (t) war |= In(hz.r, t->t.img), waw |= In(hz.w, t->t.img);
        if (depth) war |= In(hz.r, depth->t.img), waw |= In(hz.w, depth->t.img);
        if (raw) {
            Barrier(cmd, !vs_pending(true));
        } else if (war || waw) {
            if (block_now) block_now->started = true;
            PassBarrier(cmd, 0, war);
            if (war) {
                for (const Target* t : color)
                    if (t) std::erase(hz.r, t->t.img);
                if (depth) std::erase(hz.r, depth->t.img);
            }
        }
        VkRenderingAttachmentInfo ca[8]{};
        for (u32 k = 0; k < color_count; ++k) {
            ca[k].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
            if (color[k]) ca[k].imageView = color_view[k], ca[k].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
            ca[k].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD, ca[k].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
            if (k == 0 && color_clear_pending) ca[k].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR, ca[k].clearValue.color = clear_color;
        }
        const VkImageAspectFlags load_clear = depth && full_depth_clear ? clear_pending : 0;
        auto da = depth_attachments(depth, load_clear);
        VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
        ri.renderArea = {{0, 0}, {rw, rh}}, ri.layerCount = 1, ri.colorAttachmentCount = color_count, ri.pColorAttachments = color_count ? ca : nullptr;
        if (fx) {
            // Scratch images are shared across command buffers. Discard after the previous resolve has sampled them.
            VkImageMemoryBarrier2 barriers[2]{};
            for (u32 k = 0; k < color_count; ++k) {
                barriers[k] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr,
                               VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                               VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT, VK_PIPELINE_STAGE_2_COLOR_ATTACHMENT_OUTPUT_BIT,
                               VK_ACCESS_2_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_2_COLOR_ATTACHMENT_WRITE_BIT,
                               VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL, VK_QUEUE_FAMILY_IGNORED, VK_QUEUE_FAMILY_IGNORED,
                               fx->field[k], {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1}};
                ca[k].imageView = fx->view[k];
                ca[k].loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
                ca[k].clearValue = {};
                if (fx->pc.grab) ca[k].clearValue.color.float32[3] = 1.f;
            }
            const VkDependencyInfo dependency{VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr, 0, 0, nullptr, 0, nullptr, color_count, barriers};
            vkCmdPipelineBarrier2(cmd, &dependency);
            if (depth) {
                ReduceFxDepth(*fx, *depth);
                da[0].imageView = fx->depth_view;
                da[0].storeOp = VK_ATTACHMENT_STORE_OP_NONE;  // read-only, keep the reduced depth
            }
            ri.renderArea = fx->half_rect;
            fx_run = *fx;
            if (block_now) block_now->started = true;
        }
        ri.pDepthAttachment = depth ? &da[0] : nullptr;
        ri.pStencilAttachment = !fx && depth && depth->stencil ? &da[1] : nullptr;
        if (prof)
            prof_pass = ProfBegin({.a = color[0] ? color[0]->base : 0, .b = depth ? depth->base : 0, .n = rw, .m = rh, .kind = Gow3::LiveGpuProf::kPass, .samples = (u8)samples});
        if (block_now && !block_now->started) {
            block_now->started = block_now->clean = true, block_now->head.depth = depth;
            std::copy(color_view, color_view + 8, block_now->head.color);
        }
        if (temp_label_begin)
            TempLabel(cmd, std::format("pass c0 {:x} {}x{} z {:x}", color[0] ? color[0]->base : 0, rw, rh, depth ? depth->base : 0).c_str());
        TempCheck(cmd, 1, (color[0] ? color[0]->base : depth ? depth->base : 0) >> 8);
        vkCmdBeginRendering(cmd, &ri);
        if (depth) cmd_had_depth = true;
        clear_pending &= ~load_clear;  // a later texture upload may reopen this pass without clearing again
        color_clear_pending = false;
        std::copy(color_view, color_view + 8, bound_color), bound_depth = depth, rendering = true;
        pass_w.clear();
        for (const Target* t : color)
            if (t) Add(pass_w, t->t.img);
        if (depth) Add(pass_w, depth->t.img);
        use();
    };

    // Viewport: PA_CL_VPORT_* (identity when VTE disables scale/offset). Z = z_ndc * zs + zo, with z_ndc in [0, 1] (DX clip
    // space) or [-1, 1] (PA_CL_CLIP_CNTL DX_CLIP_SPACE_DEF = 0, Vulkan negativeOneToOne).
    const u32 vte = ctx[0x206], clip = ctx[0x204];
    const bool gl_clip = !(clip >> 19 & 1);
    const float xs = vte & 1 ? F(ctx[0x10F]) : 1.0f, xo = vte & 2 ? F(ctx[0x110]) : 0.0f, ys = vte & 4 ? F(ctx[0x111]) : 1.0f,
                yo = vte & 8 ? F(ctx[0x112]) : 0.0f, zs = vte & 16 ? F(ctx[0x113]) : 1.0f, zo = vte & 32 ? F(ctx[0x114]) : 0.0f;
    VkViewport vp{xo - xs, yo - ys, 2 * xs, 2 * ys, std::clamp(gl_clip ? zo - zs : zo, 0.0f, 1.0f), std::clamp(zo + zs, 0.0f, 1.0f)};
    if (vp.width <= 0 || vp.height == 0) return Count(stats.skipped), Note("degenerate viewport skipped");
    auto tl = [&](u32 r) { return std::pair<int, int>((int)(r & 0x7FFF), (int)(r >> 16 & 0x7FFF)); };
    auto [x0, y0] = tl(ctx[0x00C]);
    auto [x1, y1] = tl(ctx[0x00D]);
    for (u32 r : {0x081u, 0x090u, 0x094u}) {  // window, generic, viewport 0 scissors
        auto [a, bb] = tl(ctx[r]);
        auto [c, d] = tl(ctx[r + 1]);
        x0 = std::max(x0, a), y0 = std::max(y0, bb), x1 = std::min(x1, c), y1 = std::min(y1, d);
    }
    x1 = std::min<int>(x1, rw), y1 = std::min<int>(y1, rh);
    VkRect2D sc{{x0, y0}, {(u32)std::max(0, x1 - x0), (u32)std::max(0, y1 - y0)}};
    // An SR display depth clears the guest rectangle scaled to it (its pitch/height: the render size).
    full_depth_clear = clear_z && sc.offset.x == 0 && sc.offset.y == 0 && sc.extent.width >= (clear_z->display ? clear_z->pitch : clear_z->w) &&
                       sc.extent.height >= (clear_z->display ? clear_z->height : clear_z->h);
    const VkViewport vp_guest = vp;
    const VkRect2D sc_guest = sc;
    // A redirected draw rasterizes at the output size: viewport and scissor scale by output/render on both axes
    // (the render area follows rw/rh from the display attachments; the depth clear below keeps the guest rectangle).
    auto apply_scale = [&](const Target* eff) {
        const float sx = float(eff->w) / float(eff->pitch), sy = float(eff->h) / float(eff->height);
        vp.x = vp_guest.x * sx, vp.y = vp_guest.y * sy, vp.width = vp_guest.width * sx, vp.height = vp_guest.height * sy;
        const int ox = std::min<int>(eff->w, int(std::lround(sc_guest.offset.x * sx))), oy = std::min<int>(eff->h, int(std::lround(sc_guest.offset.y * sy)));
        const int ex = std::min<int>(eff->w, int(std::lround((sc_guest.offset.x + sc_guest.extent.width) * sx)));
        const int ey = std::min<int>(eff->h, int(std::lround((sc_guest.offset.y + sc_guest.extent.height) * sy)));
        sc = {{ox, oy}, {(u32)std::max(0, ex - ox), (u32)std::max(0, ey - oy)}};
    };

    // The draw triggering DLAA has already selected its attachments, but has yet to bind its textures.
    auto evaluate = [&] {
        DlaaEvaluate();
        if (!dlaa.rotating_scene) return;
        for (u32 k = 0; k < color_count; ++k)
            if (color[k] == dlaa.rotating_scene) {
                const VkFormat fmt = ColorFormat(ctx[0x318 + k * 15 + 4]);
                color[k] = &dlaa.output;
                color_view[k] = fmt == color[k]->fmt ? color[k]->t.view : TargetAttachment(*color[k], fmt);
                if (!k && blend_mode && !(blend_element = TargetBlendElement(*color[k]))) blend_mode = 0;
            }
    };
    // DLAA/DLSS: if a draw is about to clear the resolved scene's depth before any post draw sampled the scene
    // (e.g. Power Up menu clearing depth before its UI), evaluate now while the scene and depth are still intact.
    if (db_clear && dlaa.pending.scene && dlaa.pending.depth && !block_now &&
        ((clear_apart && clear_apart->base == dlaa.pending.depth->base) || (depth && depth->base == dlaa.pending.depth->base))) {
        const Target* const eval_s = dlaa.pending.scene;
        evaluate();
        if (const Target* disp = Redirected(eval_s->base)) {
            bool swapped = false;
            for (u32 k = 0; k < 8; ++k)
                if (color[k] && color[k]->base == eval_s->base && color[k]->samples == 1 && !color[k]->display) {
                    const VkFormat cf = ColorFormat(ctx[0x318 + k * 15 + 4]);
                    color[k] = disp, swapped = true;
                    color_view[k] = cf == disp->fmt ? disp->t.view : TargetAttachment(*disp, cf);
                }
            if (swapped) {
                std::atomic_ref(disp->rendered).store(frame, std::memory_order_relaxed);
                scale_eff = disp;
                rw = rh = ~0u;
                for (const Target* t : color)
                    if (t) rw = std::min(rw, t->w), rh = std::min(rh, t->h);
                if (depth) rw = std::min(rw, depth->w), rh = std::min(rh, depth->h);
                fit_display(disp);
                clear_z = clear_apart ? clear_apart : depth;
                full_depth_clear = clear_z && sc_guest.offset.x == 0 && sc_guest.offset.y == 0 &&
                                   sc_guest.extent.width >= (clear_z->display ? clear_z->pitch : clear_z->w) &&
                                   sc_guest.extent.height >= (clear_z->display ? clear_z->height : clear_z->h);
            }
        }
    }
    if (db_clear) {
        auto clear = [&](const Target* z, VkRect2D r) {
            if (z->display) {
                const double sx = double(z->w) / z->pitch, sy = double(z->h) / z->height;
                const int x0 = int(std::lround(r.offset.x * sx)), y0 = int(std::lround(r.offset.y * sy));
                const int x1 = int(std::lround((r.offset.x + r.extent.width) * sx)), y1 = int(std::lround((r.offset.y + r.extent.height) * sy));
                r = {{x0, y0}, {u32(std::max(0, x1 - x0)), u32(std::max(0, y1 - y0))}};
            }
            r.extent.width = std::min<u32>(r.extent.width, z->w - std::min<u32>(z->w, r.offset.x));
            r.extent.height = std::min<u32>(r.extent.height, z->h - std::min<u32>(z->h, r.offset.y));
            VkClearAttachment ca{clear_pending};
            ca.clearValue.depthStencil = {F(ctx[0x00B]), ctx[0x00A] & 0xFF};
            VkClearRect cr{r, 0, 1};
            if (ca.aspectMask && r.extent.width && r.extent.height) vkCmdClearAttachments(cmd, 1, &ca, 1, &cr);
            clear_pending = 0;
        };
        if (clear_apart) {
            EndRendering();
            if (block_now) block_now->started = true;
            const auto da = depth_attachments(clear_apart, full_depth_clear ? clear_pending : 0);
            VkRenderingInfo ri{VK_STRUCTURE_TYPE_RENDERING_INFO};
            ri.renderArea = {{0, 0}, {clear_apart->w, clear_apart->h}}, ri.layerCount = 1, ri.pDepthAttachment = &da[0];
            ri.pStencilAttachment = clear_apart->stencil ? &da[1] : nullptr;
            vkCmdBeginRendering(cmd, &ri);
            cmd_had_depth = true;
            if (!full_depth_clear) clear(clear_apart, sc);
            clear_pending = 0;
            vkCmdEndRendering(cmd);
            Add(hz.w, clear_apart->t.img);
            if (!clear_apart->display) InvalidateDisplayDepth(clear_apart->base);
        }
        if (depth) {
            begin();
            if (clear_pending) clear(depth, sc);
            if (!depth->display) InvalidateDisplayDepth(depth->base);
        }
        bool writes_color = false;
        for (u32 k = 0; k < 8; ++k) writes_color |= color[k] && target_mask >> (4 * k) & 0xF;
        if (!writes_color || mode != 1 || !(sh[0x08] | sh[0x09])) return void(Count(stats.draws));
    }
    if (sr_possible && depth && !depth->display && (z_write || st_can_write)) InvalidateDisplayDepth(depth->base);
    if (scale_eff) apply_scale(scale_eff);

    // Programs and their draw tables.
    ps_table.clear();
    static thread_local std::vector<std::pair<u64, u64>> draw_stored;
    draw_stored.clear();
    auto collect_stored = [&] {
        const u64 st = prep.stored;
        for (u32 k = 0; k < prep.fdesc.size(); ++k) {
            const u32* v = st >> k & 1 ? prep.fdesc[k] : nullptr;
            if (!v) continue;
            const u64 lo = (u64)(v[1] & 0xFFFF) << 32 | v[0], stride = v[1] >> 16 & 0x3FFF, hi = lo + std::min<u64>(stride ? stride * v[2] : v[2], 1ull << 30);
            if (lo < hi && hi <= mirror_size) draw_stored.push_back({lo, hi});
        }
    };
    // DLAA/DLSS: the anchor draw (the first past the resolve that samples the scene) evaluates before its programs
    // resolve their slots, so in SR both already bind the display target (Shader identifies them again after).
    const Target* eval_scene = nullptr;
    if (dlaa.pending.scene && !block_now) {
        const auto samples_scene = [&] {
            for (size_t k = 0; k < prep.desc.size(); ++k)
                if (const u32* t = prep.desc[k]; t && (*prep.slots)[k].kind != Gcn::SlotKind::Sampler &&
                                                 (((u64)t[0] | (u64)(t[1] & 0x3F) << 32) << 8) == dlaa.pending.scene->base)
                    return true;
            return false;
        };
        const u64 vs_addr = (u64)(sh[0x48] | (u64)sh[0x49] << 32) << 8;
        if ((ps_addr && (mode == 1 || ctx[0x203] & 0x41) && Identify(Gcn::Stage::Pixel, ps_addr, &sh[0x0C], cpu, sh[0x0A], sh[0x0B], rect, prep) &&
             (samples_scene() || prep.orb_hash == kBloomBrightPassOrbHash)) ||
            (vs_addr && Identify(Gcn::Stage::Vertex, vs_addr, &sh[0x4C], cpu, sh[0x4A], sh[0x4B], rect_vs, prep) && samples_scene()))
            eval_scene = dlaa.pending.scene, evaluate();
    }
    // SR: post-eval full-res ping-pong (DoF composite -> color grading -> HUD) redirects to output resolution, and
    // half-res motion blur (downsample + blur) redirects to half output resolution so 3:1/4:1 single-tap downsampling
    // does not alias thin lines when the camera moves.
    u64 mb_wrote_src = 0, mb_wrote_out = 0;
    if (sr_possible && !block_now && dlaa.evaluated && !scale_eff && !resolve_ps && !db_clear && !blend_mode && color[0] &&
        !color[0]->depth && !color[0]->display && color[0]->samples == 1 &&
        (color[0]->fmt == VK_FORMAT_R8G8B8A8_UNORM || color[0]->fmt == VK_FORMAT_R8G8B8A8_SRGB) &&
        ps_addr && (mode == 1 || ctx[0x203] & 0x41) &&
        Identify(Gcn::Stage::Pixel, ps_addr, &sh[0x0C], cpu, sh[0x0A], sh[0x0B], rect, prep)) {
        const auto swap_color0 = [&](const Target* disp) {
            const VkFormat cf = ColorFormat(ctx[0x318 + 4]);
            color[0] = disp, scale_eff = disp;
            color_view[0] = cf == disp->fmt ? disp->t.view : TargetAttachment(*disp, cf);
            rw = disp->w, rh = disp->h;
            if (depth) rw = std::min(rw, depth->w), rh = std::min(rh, depth->h);
            fit_display(disp);
            apply_scale(disp);
        };
        if (color[0]->w == dlaa.feat_w && color[0]->h == dlaa.feat_h) {
            bool reads_disp = false;
            for (size_t k = 0; k < prep.desc.size() && !reads_disp; ++k)
                if (const u32* t = prep.desc[k]; t && (*prep.slots)[k].kind != Gcn::SlotKind::Sampler) {
                    const u64 tb = ((u64)t[0] | (u64)(t[1] & 0x3F) << 32) << 8;
                    if (tb != color[0]->base && RedirectedRead(tb)) reads_disp = true;
                }
            if (reads_disp) {
                BeginDisplayRedirect(*color[0]);
                if (const Target* disp = Redirected(color[0]->base)) swap_color0(disp);
            }
        } else if (!skip_motion_blur && std::abs(int(color[0]->w) - int(dlaa.feat_w / 2)) <= 1 &&
                   std::abs(int(color[0]->h) - int(dlaa.feat_h / 2)) <= 1) {
            if (prep.orb_hash == kMotionBlurCompositeOrbHash && !(bc0 >> 30 & 1)) {
                bool reads_disp = false;
                for (size_t k = 0; k < prep.desc.size() && !reads_disp; ++k)
                    if (const u32* t = prep.desc[k]; t && (*prep.slots)[k].kind != Gcn::SlotKind::Sampler) {
                        const u64 tb = ((u64)t[0] | (u64)(t[1] & 0x3F) << 32) << 8;
                        if (tb != color[0]->base && RedirectedRead(tb)) reads_disp = true;
                    }
                if (reads_disp) {
                    if (Target* mb = EnsureSrMbTarget(dlaa.mb_src, *color[0])) mb_wrote_src = color[0]->base, swap_color0(mb);
                }
            } else if (prep.orb_hash == kMotionBlurPassOrbHash && dlaa.mb_src_base) {
                if (Target* mb = EnsureSrMbTarget(dlaa.mb_out, *color[0])) mb_wrote_out = color[0]->base, swap_color0(mb);
            }
        }
    }
    u64 vs_mask = 0, unused = 0;
    waiting = false;
    read_prog = (u64)(sh[0x48] | (u64)sh[0x49] << 32) << 8;
    vs_const_patches.clear();
    const_patches = &vs_const_patches;
    const ShaderRef vs = Shader(Gcn::Stage::Vertex, (u64)(sh[0x48] | (u64)sh[0x49] << 32) << 8, &sh[0x4C], cpu, sh[0x4A], sh[0x4B], vs_mask, rect_vs, vs_table);
    const_patches = nullptr;
    if (vs) collect_stored();
    // A draw past the evaluation that projects with the jittered camera lands on the unjittered output (the Power Up
    // menu's 3D text): its constants carry this frame's jittered view-projection verbatim, its viewport takes the jitter out.
    const auto& cam = dlaa.camera;
    const bool unjitter = dlaa.evaluated && !block_now && vs && (cam.jitter_x != 0.0f || cam.jitter_y != 0.0f) &&
                          !std::ranges::search(vs_table, cam.jittered).empty();
    const size_t vs_stored = draw_stored.size();
    const bool probe_vs = prep.in.probe;
    const bool clear_vs = rect_vs && ClearVs(prep.in.code);
    const bool velocity_vs = prep.in.object_motion != 0;
    const u64 vs_orb = prep.orb_hash;
    const bool shadow_quad = vs && prim == 6 && op == 0x2D && b[0] == 4 && instances <= 1 && mask0 == VK_COLOR_COMPONENT_B_BIT &&
                             !stats.trace && !boom_on && vs_const_patches.empty() && draw_stored.empty() && ShadowQuad(prep.pkey, prep.in, vs_table);
    vs_rts = draw_rts.size();
    // Depth-only passes still run the PS when it exports Z or kills (DB_SHADER_CONTROL Z_EXPORT / KILL_ENABLE).
    if (sr_possible) {  // SR: a PS rasterizing into a display target (this one, or the anchor's swap below) sees guest pixel positions
        const Target* f = scale_eff;
        for (u32 k = 0; k < 8 && !f && eval_scene; ++k)
            if (color[k] && color[k]->base == eval_scene->base) f = Redirected(eval_scene->base);
        sr_frag = f ? std::bit_cast<u32>(float(f->pitch) / float(f->w)) | u64(std::bit_cast<u32>(float(f->height) / float(f->h))) << 32 : 0;
    }
    ps_const_patches.clear();
    const_patches = &ps_const_patches;
    ShaderRef ps = ps_addr && (mode == 1 || ctx[0x203] & 0x41)
                       ? Shader(Gcn::Stage::Pixel, ps_addr, &sh[0x0C], cpu, sh[0x0A], sh[0x0B], unused, rect, ps_table, blend_mode)
                       : ShaderRef{};
    const_patches = nullptr;
#ifdef GOW3_OFFLINE
    if (ps && ((prep.distortion && fx_ablate == "distortion") || (prep.particle && fx_ablate == "all"))) return;
#endif
    if (ps) collect_stored();
    const Target* color0_eff = blend_mode && color[0] ? Redirected(color[0]->base) : nullptr;
    if (blend_mode && std::any_of(draw_rts.begin(), draw_rts.end(), [&](const auto& use) { return use.first == (color0_eff ? color0_eff->t.img : color[0]->t.img); })) {
        blend_mode = 0;
        draw_rts.resize(vs_rts);
        draw_stored.resize(vs_stored);
        ps_const_patches.clear();
        const_patches = &ps_const_patches;
        ps = Shader(Gcn::Stage::Pixel, ps_addr, &sh[0x0C], cpu, sh[0x0A], sh[0x0B], unused, rect, ps_table);
        const_patches = nullptr;
        if (ps) collect_stored();
    }
    // DLAA evaluates the resolved scene, with the transparents drawn over it since, before the first draw that samples
    // it: the post chain. Draws past the resolve record serially (DlaaResolveDraw), so this is the walk's own thread.
    if (dlaa.pending.scene && !block_now &&
        std::any_of(draw_rts.begin(), draw_rts.end(), [&](const auto& use) { return use.first == dlaa.pending.scene->t.img; })) {
        eval_scene = dlaa.pending.scene;
        DlaaEvaluate(false);  // slots already point at the input: native AA must copy back
    }
    if (dlaa.bloom_pending.hdr && !block_now && ps && prep.orb_hash == kBloomBrightPassOrbHash) DlaaBloom();
    // The anchor draw resolved its attachments before the evaluation: point them at the display target instead,
    // with the render area and viewport/scissor scaled to it, and the hazards on the image actually used.
    if (const Target* disp = eval_scene ? Redirected(eval_scene->base) : nullptr) {
        bool swapped = false;
        for (u32 k = 0; k < 8; ++k)
            if (color[k] && color[k]->base == eval_scene->base && color[k]->samples == 1 && !color[k]->display) {
                const VkFormat cf = ColorFormat(ctx[0x318 + k * 15 + 4]);
                color[k] = disp, swapped = true;
                color_view[k] = cf == disp->fmt ? disp->t.view : TargetAttachment(*disp, cf);
            }
        if (swapped) {
            std::atomic_ref(disp->rendered).store(frame, std::memory_order_relaxed);
            rw = rh = ~0u;
            for (const Target* t : color)
                if (t) rw = std::min(rw, t->w), rh = std::min(rh, t->h);
            if (depth) rw = std::min(rw, depth->w), rh = std::min(rh, depth->h);
            fit_display(disp);
            apply_scale(disp);
            for (auto& u : draw_rts)
                if (u.first == eval_scene->t.img) u.first = disp->t.img;
            if (blend_mode && color[0] == disp) {
                if (disp->t.usage & VK_IMAGE_USAGE_STORAGE_BIT)
                    blend_element = TargetBlendElement(*disp);
                else {  // no storage image for the interlock: redo the PS as a plain draw (as the self-sample redo)
                    blend_mode = 0;
                    draw_rts.resize(vs_rts);
                    draw_stored.resize(vs_stored);
                    ps_const_patches.clear();
                    const_patches = &ps_const_patches;
                    ps = Shader(Gcn::Stage::Pixel, ps_addr, &sh[0x0C], cpu, sh[0x0A], sh[0x0B], unused, rect, ps_table);
                    const_patches = nullptr;
                    if (ps) collect_stored();
                }
            }
        }
    }
    // The scene's resolve and the depth it samples, for the pass that follows it (SceneResolved).
    const bool scene_resolve = ps && prep.scene_resolve && !blend_mode && color[0] && color[0]->samples == 1;
    const u64 resolve_db_base = (u64)ctx[0x014] << 8;  // the resolve draw's DB target (DLAA's depth when bound_depth is not it)
    const Target* const resolve_depth = scene_resolve ? SampledDepth(vs_rts, *color[0]) : nullptr;
    if (dlaa.on && prep.velocity_resolve && color[0]) BeginDlaaVelocityPass(*color[0]);
    const bool object_motion = velocity_vs && ps && prep.in.object_motion && color_count == 1 && !blend_mode;
    if (object_motion) {
        color[1] = &dlaa.objects;
        color_view[1] = dlaa.objects.t.view;
        color_count = 2;
    } else if (dlaa.velocity_base && (block_now || (!dlaa.pending.scene && !dlaa.evaluated)) && ps && !prep.velocity_resolve &&
               (u64(ctx[0x318]) << 8) == dlaa.velocity_base) {
        // Not between the resolve and the evaluation (serial): particles add their own motion to the same target there.
        DlaaUnknownVelocityDraw(vs_orb, prep.orb_hash);
    }
    if (blend_mode) {
        ps_table.push_back(blend_element);
        draw_rts.push_back({color[0]->t.img, true});
        color_view[0] = VK_NULL_HANDLE;  // written by the PS through its storage view, not as an attachment
    }
    const ShaderRef gs = rect && !rect_vs ? RectGs(vs_mask) : ShaderRef{};
    // No PS program: the draw only touches depth/stencil (color writes masked below).
    if (!vs || (ps_addr && mode == 1 && !ps) || (rect && !rect_vs && !gs)) {
        stores.clear(), Count(stats.skipped);
        if (!waiting) Note(std::format("draw without {} skipped", !vs ? "VS" : rect && !rect_vs && !gs ? "rect GS" : "PS"));
        return;
    }
    // Only full, unconditional SDK clears. Zero and one survive the half-float export exactly on every driver.
    const bool native_clear = !stats.trace && clear_vs && ps && mode == 1 && color[0] && color[0]->w == rw && color[0]->h == rh &&
                              (target_mask & 15) == 15 && (col_format & 15) == 4 &&
                              (ColorFormat(info0) == VK_FORMAT_R8G8B8A8_UNORM || ColorFormat(info0) == VK_FORMAT_R8G8B8A8_SRGB) &&
                              std::none_of(color + 1, color + 8, [](const Target* t) { return t != nullptr; }) && !(bc0 >> 30 & 1) &&
                              (!depth || db_clear || !z_effect) && !(ctx[0x2DC] & 1) && instances <= 1 && !pred &&
                              query_next == ~0u && query_on == ~0u && !query_open && !boom_on &&
                              vp.x == 0 && vp.width == rw && ((vp.y == 0 && vp.height == rh) || (vp.y == rh && vp.height == -float(rh))) &&
                              sc.offset.x == 0 && sc.offset.y == 0 && sc.extent.width == rw && sc.extent.height == rh &&
                              prep.in.code.size() >= std::size(kClearPs) && std::equal(std::begin(kClearPs), std::end(kClearPs), prep.in.code.begin()) &&
                              ps_table.size() == 4 && std::all_of(ps_table.begin(), ps_table.end(), [](u32 v) { return v == 0 || v == 0x3F800000; }) &&
                              vs_const_patches.empty() && ps_const_patches.empty() && draw_stored.empty();
    if (native_clear) {
        const auto swz = AmdGpu::MrtSwizzle(info0 >> 11 & 3, AmdGpu::DataFormat(info0 >> 2 & 0x1F));
        for (u32 k = 0; k < 4; ++k) clear_color.float32[k] = F(ps_table[swz.Map(k)]);
        color_clear_pending = true;
        begin();
        if (color_clear_pending) {
            const VkClearAttachment ca{VK_IMAGE_ASPECT_COLOR_BIT, 0, {.color = clear_color}};
            const VkClearRect cr{sc, 0, 1};
            vkCmdClearAttachments(cmd, 1, &ca, 1, &cr);
        }
        if ((ctx[0x31D] & 0x1F) == 8) WriteBackTarget(*color[0], ((ctx[0x319] & 0x7FF) + 1) * 8, sc);
        WriteBack(), Count(stats.draws);
        return;
    }
    BlendState& bs = blend_memo;
    if (color_count) {
        u32 key[18]{bool(ps) | color_count << 9 | u32(object_motion) << 17, target_mask};
        for (u32 k = 0; k < color_count; ++k) key[0] |= u32(color[k] != nullptr) << (k + 1), key[2 + k] = ctx[0x1E0 + k], key[10 + k] = ctx[0x31C + k * 15];
        if (std::memcmp(bs.key, key, sizeof(key))) {
            std::memcpy(bs.key, key, sizeof(key)), bs.square = false, bs.square_color_mask = 0, bs.square_alpha_mask = 0, bs.unsupported = 0;
            for (u32 k = 0; k < color_count; ++k) {
                if (object_motion && k == 1) {
                    bs.blend[k] = true;
                    bs.mask[k] = 0xf;
                    bs.eq[k] = {VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD,
                                VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD};
                    bs.square_blend[k] = false;
                    continue;
                }
                const u32 bc = ctx[0x1E0 + k], info = ctx[0x31C + k * 15], nt = info >> 8 & 7;  // CB_COLOR_INFO NUMBER_TYPE: 0 UNORM, 6 SRGB
                const bool sep = bc >> 29 & 1;
                u32 cs = bc & 0x1F, cf = bc >> 5 & 7, cd = bc >> 8 & 0x1F, as = sep ? bc >> 16 & 31 : cs, af = sep ? bc >> 21 & 7 : cf,
                    ad = sep ? bc >> 24 & 31 : cd;
                bs.blend[k] = color[k] && bc >> 30 & 1;
                // CB_TARGET_MASK names exported components: the export swizzle (COMP_SWAP) moves them to image channels.
                bs.mask[k] = color[k] && ps ? AmdGpu::MrtSwizzle(info >> 11 & 3, AmdGpu::DataFormat(info >> 2 & 0x1F)).ApplyMask(target_mask >> (4 * k) & 0xF) : 0;
                const MinMax rc = RewriteMinMax(cs, cf, cd, nt == 0 || nt == 6, false), ra = RewriteMinMax(as, af, ad, nt == 0 || nt == 6, true);
                const bool wc = bs.blend[k] && bs.mask[k] & 7, wa = bs.blend[k] && bs.mask[k] & 8;
                bs.unsupported += (wc && rc == MinMax::Unsupported) || (wa && ra == MinMax::Unsupported);
                const bool sc_c = wc && rc == MinMax::Squared, sc_a = wa && ra == MinMax::Squared;
                bs.square |= sc_c || sc_a;
                if (sc_c) bs.square_color_mask |= u8(1u << k);
                if (sc_a) bs.square_alpha_mask |= u8(1u << k);
                bs.eq[k] = {BlendFactor(cs), BlendFactor(cd), BlendOp(cf), BlendFactor(as), BlendFactor(ad), BlendOp(af)};
                bs.square_blend[k] = bs.mask[k] != 0;  // second draw: dst * dst on squared channels, dst elsewhere
                bs.square_eq[k] = {VK_BLEND_FACTOR_ZERO, sc_c ? VK_BLEND_FACTOR_DST_COLOR : VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD,
                                   VK_BLEND_FACTOR_ZERO, sc_a ? VK_BLEND_FACTOR_DST_ALPHA : VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD};
            }
        }
        for (u32 n = bs.unsupported; n; --n) Note("scaled MIN/MAX blend not representable");
    }
    if (ps && prep.particle && particle_half && samples == 1 && mode == 1 && !z_write && !stencil_eff && !db_clear && !clear_apart &&
        !blend_mode && !bs.square && !(ctx[0x2DC] & 1) && !pred && query_next == ~0u && query_on == ~0u && !query_open &&
        !stats.trace && !boom_on && !object_motion && draw_stored.empty()) {
        static thread_local FxRun candidate;
        candidate = {};
        if (PrepareFx(candidate, grab, cpu, ps, rw, rh, color_count, color_view, sc, depth)) {
            fx = &candidate;
            vp.x *= 0.5f, vp.y *= 0.5f, vp.width *= 0.5f, vp.height *= 0.5f;
            sc = fx->half_rect;
            bs.key[0] = ~0u;  // rebuild the guest blend state for the next draw
            for (u32 k = 0; k < color_count; ++k) {
                bs.mask[k] = 15;
                bs.eq[k] = {VK_BLEND_FACTOR_SRC_ALPHA, fx->eq[k].dstColorBlendFactor, VK_BLEND_OP_ADD,
                            fx->pc.grab ? VK_BLEND_FACTOR_ZERO : VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD};
            }
        }
    }
    FixedPipelineState raw_state{};
    CompiledPipeline pl{};
    if (caps.path != ShaderPath::Objects) {
        raw_state.color_count = u8(color_count);
        for (u32 k = 0; k < color_count; ++k) {
            raw_state.color_formats[k] = object_motion && k == 1 ? dlaa.objects.fmt :
                                         color_view[k] ? ColorFormat(ctx[0x318 + k * 15 + 4]) : VK_FORMAT_UNDEFINED;
            raw_state.blend[k] = {u8(bs.blend[k] ? 1 : 0), u8(bs.mask[k]),
                                  u8(bs.eq[k].srcColorBlendFactor), u8(bs.eq[k].dstColorBlendFactor), u8(bs.eq[k].colorBlendOp),
                                  u8(bs.eq[k].srcAlphaBlendFactor), u8(bs.eq[k].dstAlphaBlendFactor), u8(bs.eq[k].alphaBlendOp)};
        }
        raw_state.depth_format = depth ? depth->fmt : VK_FORMAT_UNDEFINED;
        raw_state.stencil_format = (depth && depth->stencil) ? depth->fmt : VK_FORMAT_UNDEFINED;
        raw_state.samples = u8(std::max(1u, samples));
        raw_state.topology_class = (rect && !rect_vs) ? 2
                                   : topo == VK_PRIMITIVE_TOPOLOGY_POINT_LIST ? 0
                                   : (topo == VK_PRIMITIVE_TOPOLOGY_LINE_LIST || topo == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP) ? 1
                                   : 2;
        raw_state.flags = (gl_clip ? FixedPipelineState::kNegOne : 0) |
                          ((clip >> 26 & 3) ? FixedPipelineState::kDepthClamp : 0) |
                          ((ctx[0x2DC] & 1) ? FixedPipelineState::kAlphaToCoverage : 0) |
                          (ps ? FixedPipelineState::kHasPs : 0) |
                          (gs ? FixedPipelineState::kHasGs : 0);
        const bool want_square = color_count && !blend_mode && !(z_write || stencil_eff);
        raw_state.square_color_mask = want_square ? bs.square_color_mask : 0;
        raw_state.square_alpha_mask = want_square ? bs.square_alpha_mask : 0;
        pl = GetGraphicsPipeline(vs, ps, gs, raw_state, cpu);
        if (!pl.main) {
            stores.clear(), Count(stats.skipped);
            if (!waiting) Note("draw without pipeline skipped");
            return;
        }
    }
    auto put = [&](const std::vector<u32>& t) {
        const u64 n = t.size() * 4, at = TableAt(n, table_align);
        if (at != ~0ull) std::memcpy(TablePtr() + at, t.data(), n);
        return (u32)at;
    };
    if (probe_vs) {
        const u64 at = vertex_probe.addr + u64(stat_count) * kVertexProbe;
        vs_table.push_back((u32)at), vs_table.push_back((u32)(at >> 32));
    } else if (!stats.trace && boom_on) {  // this draw's exploded-vertex record (the last one shared past the end)
        const u32 k = std::min(boom_next.fetch_add(1, std::memory_order_relaxed), kBoomDraws - 1);
        const u64 at = boom_buf.addr + ((u64)slot * kBoomDraws + k) * kBoomRec;
        vs_table.push_back((u32)at), vs_table.push_back((u32)(at >> 32));
        boom_meta[slot][k] = {(u64)(sh[0x48] | (u64)sh[0x49] << 32) << 8, ps_addr, (op == 0x2D ? b[0] : op == 0x27 ? b[3] : b[2]) * std::max(1u, instances)};
        std::copy_n(&sh[0x4C], 16, boom_meta[slot][k].user);
        BoomUser(&sh[0x4C], cpu);
    }
    const u32 offsets[2]{vs_table.empty() ? 0 : put(vs_table), ps_table.empty() ? 0 : put(ps_table)};
    if (offsets[0] == ~0u || offsets[1] == ~0u) return stores.clear(), Count(stats.skipped), Note("draw tables full");
    const bool has_patches = !vs_const_patches.empty() || !ps_const_patches.empty();
    if (has_patches) ApplyConstPatches(vs_const_patches, offsets[0], ps_const_patches, offsets[1]);
    if (!draw_stored.empty()) {
        if (!has_patches) {
            EndRendering(false);
            if (!hz.fenced) hz.all = true;
            Barrier(cmd);
        }
        for (const auto& [lo, hi] : draw_stored) {
            BindPages(lo, hi);
            PushWrite({lo, hi, std::atomic_ref(write_seq).fetch_add(1) + 1, nullptr});
        }
        if (in_worker) {
            std::scoped_lock nl(note_lock);
            storage_draw_progs.insert(draw_ps_addr ^ (draw_vs_addr * 0x9E3779B97F4A7C15ull));
            has_storage_draw_progs.store(true, std::memory_order_relaxed);
        }
    }
    begin();
    RenderProbe::Scope state_time(RenderProbe::State);
    RenderProbe::Cmd(RenderProbe::Tables, 2);
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1, 1, &table_sets[slot], 2, offsets);
    Push push;
    std::copy_n(&sh[0x4C], 16, push.user[0]), std::copy_n(&sh[0x0C], 16, push.user[1]);
    // Push constants last through the command buffer: only the dword span that differs from its last push (~4 of 32).
    constexpr u32 kPushWords = sizeof(Push) / 4;
    u64 diff = (1ull << kPushWords) - 1;
    if (dyn.pushed) {
        const u32 *now = (const u32*)&push, *was = (const u32*)&dyn.push;
        diff = 0;
        for (u32 k = 0; k < kPushWords; ++k) diff |= u64(now[k] != was[k]) << k;
    }
    if (diff) {
        const u32 lo = std::countr_zero(diff), hi = 64 - std::countl_zero(diff);
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, lo * 4, (hi - lo) * 4, (const u32*)&push + lo), dyn.push = push, dyn.pushed = true;
    }
    // Dynamic state: each group is emitted only when it differs from what this command buffer last recorded.
    auto changed_n = [](auto* last, const auto* now, size_t n) {
        if (std::memcmp(last, now, n * sizeof(*now)) == 0) return false;
        std::memcpy(last, now, n * sizeof(*now));
        return true;
    };
    auto changed = [&](auto& last, const auto& now) { return changed_n(&last, &now, 1); };
    const bool first = !dyn.valid;
    decltype(dyn) prof_before;  // profile: state groups this draw changes
    if (prof == 2) prof_before = dyn;
    if (first) {  // fixed for every draw
        RenderProbe::Cmd(RenderProbe::Fixed, caps.path == ShaderPath::Objects ? 4 : 1);
        dyn.valid = true;
        vkCmdSetRasterizerDiscardEnable(cmd, VK_FALSE);
        if (caps.path == ShaderPath::Objects) {
            SetPolygonMode(cmd, VK_POLYGON_MODE_FILL);
            SetLogicOpEnable(cmd, VK_FALSE);
            vkCmdSetLineWidth(cmd, 1.0f);
            SetVertexInput(cmd, 0, nullptr, 0, nullptr);
        }
    }
    if (caps.path == ShaderPath::Objects) {
        const VkShaderStageFlagBits stages[]{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_GEOMETRY_BIT, VK_SHADER_STAGE_FRAGMENT_BIT,
                                             VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT};
        const VkShaderEXT bound[]{vs.obj, gs.obj, ps.obj, VK_NULL_HANDLE, VK_NULL_HANDLE};
        u32 lo = 0, hi = first ? 5 : 3;
        while (!first && lo < hi && dyn.shaders[lo] == bound[lo]) ++lo;
        while (!first && hi > lo && dyn.shaders[hi - 1] == bound[hi - 1]) --hi;
        if (lo < hi) RenderProbe::Cmd(RenderProbe::Shaders), BindShaders(cmd, hi - lo, stages + lo, bound + lo), std::copy(bound + lo, bound + hi, dyn.shaders + lo);
    } else {
        if (dyn.pipeline != pl.main || first)
            RenderProbe::Cmd(RenderProbe::Shaders), dyn.pipeline = pl.main, vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl.main);
    }
    if (SetNegativeOneToOne && (dyn.neg_one != gl_clip || first))
        RenderProbe::Cmd(RenderProbe::Clip), dyn.neg_one = gl_clip, SetNegativeOneToOne(cmd, gl_clip);
    if (unjitter) vp.x -= cam.jitter_x * vp.width * 0.5f, vp.y -= cam.jitter_y * vp.height * 0.5f;
    if (changed(dyn.vp, vp) || first) RenderProbe::Cmd(RenderProbe::Viewport), vkCmdSetViewportWithCount(cmd, 1, &vp);

    // Raster, depth/stencil, blend: all dynamic.
    const u32 su = ctx[0x205];
    const VkCullModeFlags cull = rect ? VK_CULL_MODE_NONE : (su & 1 ? VK_CULL_MODE_FRONT_BIT : 0) | (su & 2 ? VK_CULL_MODE_BACK_BIT : 0);
    // DB_ALPHA_TO_MASK ALPHA_TO_MASK_ENABLE: cutouts (grilles, foliage) on MSAA targets. ZCLIP_NEAR/FAR_DISABLE: clamp
    // instead of clip. POLY_OFFSET_FRONT_ENABLE: PA_SU_POLY_OFFSET_FRONT_SCALE (1/16 units per slope) and _OFFSET,
    // clamped by _CLAMP.
    const u32 raster[8]{samples, ctx[0x2DC] & 1, (clip >> 26 & 3) != 0, cull, u32(su & 4 ? VK_FRONT_FACE_CLOCKWISE : VK_FRONT_FACE_COUNTER_CLOCKWISE),
                        (su >> 11 & 3) != 0, (u32)topo, (topo == VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP || topo == VK_PRIMITIVE_TOPOLOGY_LINE_STRIP) && ctx[0x2A5] & 1};
    if (const u32 old_samples = dyn.raster[0]; changed(dyn.raster, raster) || first) {
        RenderProbe::Cmd(RenderProbe::Raster, 7);
        if (raster[0] != old_samples || first) {
            if (SetSamples) RenderProbe::Cmd(RenderProbe::Raster), SetSamples(cmd, VkSampleCountFlagBits(samples));
            if (SetSampleMask) {
                RenderProbe::Cmd(RenderProbe::Raster);
                const VkSampleMask sample_mask = ~0u;
                SetSampleMask(cmd, VkSampleCountFlagBits(samples), &sample_mask);
            }
        }
        if (SetAlphaToCoverage) SetAlphaToCoverage(cmd, raster[1]);
        if (SetDepthClamp) SetDepthClamp(cmd, raster[2]);
        vkCmdSetCullMode(cmd, raster[3]);
        vkCmdSetFrontFace(cmd, VkFrontFace(raster[4]));
        vkCmdSetDepthBiasEnable(cmd, raster[5]);
        vkCmdSetPrimitiveTopology(cmd, topo);
        vkCmdSetPrimitiveRestartEnable(cmd, raster[7]);
    }
    if (raster[5]) {
        const float bias[3]{F(ctx[0x2E1]), F(ctx[0x2DF]), F(ctx[0x2E0]) / 16.0f};
        if (changed(dyn.bias, bias) || !dyn.bias_set)
            dyn.bias_set = true, RenderProbe::Cmd(RenderProbe::Bias), vkCmdSetDepthBias(cmd, bias[0], bias[1], bias[2]);
    }
    // A clearing draw leaves the clear value.
    const u32 dz[5]{depth && z_test && !db_clear, depth && z_write && !db_clear, depth_control >> 4 & 7, depth && depth->stencil && stencil_eff && !db_clear,
                    depth && z_bounds && !db_clear};
    if (changed(dyn.depth, dz) || first) {
        RenderProbe::Cmd(RenderProbe::Depth, 5);
        vkCmdSetDepthTestEnable(cmd, dz[0]);
        vkCmdSetDepthWriteEnable(cmd, dz[1]);
        vkCmdSetDepthCompareOp(cmd, (VkCompareOp)dz[2]);
        vkCmdSetStencilTestEnable(cmd, dz[3]);
        if (caps.path == ShaderPath::Objects || caps.depth_bounds) vkCmdSetDepthBoundsTestEnable(cmd, dz[4]);
    }
    if (dz[4]) {
        const float bmin = std::clamp(F(ctx[0x008]), 0.0f, 1.0f), bmax = std::clamp(F(ctx[0x009]), bmin, 1.0f);
        const float bounds[2]{bmin, bmax};
        if (changed(dyn.bounds, bounds) || first) RenderProbe::Cmd(RenderProbe::Bounds), vkCmdSetDepthBounds(cmd, bounds[0], bounds[1]);
    }
    const u32 ref = ctx[0x10C], back = depth_control >> 7 & 1, rb = back ? ctx[0x10D] : ref;
    VkRect2D draw_sc = sc;
    // The projection writes 1 outside the atlas rect, an identity for unscaled MIN on UNORM.
    if (shadow_quad && ps && !blend_mode && col_format == 4 && (bc0 >> 30 & 1) && (bc0 & 0x1fff) == 0x141 &&
        ColorFormat(info0) == VK_FORMAT_R8G8B8A8_UNORM && std::none_of(color + 1, color + 8, [](const Target* t) { return t != nullptr; }) &&
        !db_clear && !z_write && (!stencil || (!(ref >> 16 & 0xFF) && !(rb >> 16 & 0xFF))) && !raster[1] && !pred &&
        query_next == ~0u && query_on == ~0u && !query_open && ctx[0x1B3] == 2 && ctx[0x1B4] == 2 && ctx[0x191] == 0 &&
        vp.x == 0 && vp.y == rh && vp.width == rw && vp.height == -float(rh) &&
        draw_rts.size() == vs_rts + 2 && ShadowProjection(prep.pkey, prep.in, ps_table, prep.desc))
        draw_sc = ShadowScissor(sc, vp, ps_table);
    if (changed(dyn.sc, draw_sc) || first) RenderProbe::Cmd(RenderProbe::Scissor), vkCmdSetScissorWithCount(cmd, 1, &draw_sc);
    if (dz[3]) {
        const u32 sc_ctl = ctx[0x10B];
        const u32 st[14]{sc_ctl & 0xF, sc_ctl >> 4 & 0xF, sc_ctl >> 8 & 0xF, depth_control >> 8 & 7, (back ? sc_ctl >> 12 : sc_ctl) & 0xF,
                         (back ? sc_ctl >> 16 : sc_ctl >> 4) & 0xF, (back ? sc_ctl >> 20 : sc_ctl >> 8) & 0xF,
                         back ? depth_control >> 20 & 7 : depth_control >> 8 & 7, ref & 0xFF, ref >> 8 & 0xFF, ref >> 16 & 0xFF, rb & 0xFF, rb >> 8 & 0xFF,
                         rb >> 16 & 0xFF};
        if (changed(dyn.stencil, st) || !dyn.stencil_set) {
            dyn.stencil_set = true;
            RenderProbe::Cmd(RenderProbe::Stencil, 8);
            vkCmdSetStencilOp(cmd, VK_STENCIL_FACE_FRONT_BIT, StencilOp(st[0]), StencilOp(st[1]), StencilOp(st[2]), (VkCompareOp)st[3]);
            vkCmdSetStencilOp(cmd, VK_STENCIL_FACE_BACK_BIT, StencilOp(st[4]), StencilOp(st[5]), StencilOp(st[6]), (VkCompareOp)st[7]);
            vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_BIT, st[8]);
            vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_BIT, st[9]);
            vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_BIT, st[10]);
            vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_BACK_BIT, st[11]);
            vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_BACK_BIT, st[12]);
            vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_BACK_BIT, st[13]);
        }
    }
    const Target* probe_target = blend_mode ? color[0] : nullptr;
    if (color_count) {
        for (u32 k = 0; k < color_count && !probe_target; ++k) probe_target = bs.mask[k] ? color[k] : nullptr;
        const bool first_blend = dyn.blend_count == 0, more = color_count > dyn.blend_count;
        if (more) dyn.blend_count = color_count;
        if (SetBlendEnable && (changed_n(dyn.blend, bs.blend, color_count) || more))
            RenderProbe::Cmd(RenderProbe::Blend), SetBlendEnable(cmd, 0, color_count, bs.blend);
        if (SetBlendEquation && (changed_n(dyn.eq, bs.eq, color_count) || more))
            RenderProbe::Cmd(RenderProbe::Blend), SetBlendEquation(cmd, 0, color_count, bs.eq);
        if (SetWriteMask && (changed_n(dyn.mask, bs.mask, color_count) || more))
            RenderProbe::Cmd(RenderProbe::Blend), SetWriteMask(cmd, 0, color_count, bs.mask);
        const float constants[4]{F(ctx[0x105]), F(ctx[0x106]), F(ctx[0x107]), F(ctx[0x108])};
        if (changed(dyn.constants, constants) || first_blend) RenderProbe::Cmd(RenderProbe::Blend), vkCmdSetBlendConstants(cmd, constants);
    }

    state_time.End();
    const u32 inst = std::max(1u, instances);
    u32 first_index = 0;
    if (op != 0x2D) {
        // A window runs from four bytes past a 4 GB multiple to the next one (4 GB - 4 bytes, aligned for both index types).
        // ANV, AMD and Intel's Windows driver keep a binding's byte count in 32 bits; without VK_KHR_maintenance5 the binding
        // runs to the mirror's end, a multiple of 4 GB, so they see (-offset) mod 4 GB bytes: from the window's start, the
        // window's size, the same one maintenance5 binds; from a 4 GB multiple, none (every index reads 0).
        // Indices outside one window are bound at their own address: whole with maintenance5, up to the next multiple without.
        const u64 addr = op == 0x27 ? ((u64)b[1] | (u64)(b[2] & 0xFFFF) << 32) : index_base + (u64)b[1] * index_size;
        const u64 bytes = (u64)(op == 0x27 ? b[3] : b[2]) * index_size;
        // Indices past the mirror's end (above 16 GB when the driver could not reserve 32) cannot be bound.
        if (addr + bytes > mirror_size) return stores.clear(), Count(stats.skipped), Note("indices beyond the mirror skipped");
        const u64 line = addr & ~(kIndexWindow - 1);  // the 4 GB multiple at or below the indices
        const bool inside = addr >= line + 4 && addr + bytes <= line + kIndexWindow;
        const u64 window = inside ? line + 4 : addr;
        if (!BindIndex2 && (addr == line || addr + bytes > line + kIndexWindow)) Note("indices at or across a 4 GB multiple without VK_KHR_maintenance5");
        Track(addr, addr + bytes), NoteRead(addr, addr + bytes);
        const VkIndexType type = index_size == 4 ? VK_INDEX_TYPE_UINT32 : VK_INDEX_TYPE_UINT16;
        auto bind_index = [&] {
            RenderProbe::Cmd(RenderProbe::Index);
            if (BindIndex2) BindIndex2(cmd, mirror, window, std::min(mirror_size - window, kIndexWindow - 4), type);
            else vkCmdBindIndexBuffer(cmd, mirror, window, type);
        };
        if (dyn.index != window || dyn.index_type != type) dyn.index = window, dyn.index_type = type, bind_index();
        first_index = u32((addr - window) / index_size);
        if (stats.trace) {  // TEMP index probe: what the CPU reads at the index address, then the draw once per way of binding
            const u32 n = op == 0x27 ? b[3] : b[2], cut = raster[7] ? (index_size == 4 ? ~0u : 0xFFFFu) : 0, base = ctx[0x102];
            const u8* at = (const u8*)cpu(addr, bytes);
            u32 lo = ~0u, hi = 0;
            std::string head;
            for (u32 k = 0; at && k < n; ++k) {
                const u32 v = index_size == 4 ? ((const u32*)at)[k] : ((const u16*)at)[k];
                if (k < 6) head += std::format(" {}", v);
                if (!raster[7] || v != cut) lo = std::min(lo, v), hi = std::max(hi, v);
            }
            stats.trace_lines.back() += std::format(" | I {:x} x{} first {} base {} cpu {}{}", addr, index_size, first_index, (int)base,
                                                    lo <= hi ? std::format("[{}, {}] head", lo, hi) : "unreadable", head);
            if (index_probe.buf && index_probes.size() < kProbes) {
                if (caps.path == ShaderPath::Objects) {
                    if (index_probe_vs) {
                        const VkShaderStageFlagBits stages[]{VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_GEOMETRY_BIT, VK_SHADER_STAGE_FRAGMENT_BIT,
                                                             VK_SHADER_STAGE_TESSELLATION_CONTROL_BIT, VK_SHADER_STAGE_TESSELLATION_EVALUATION_BIT};
                        const VkShaderEXT bound[]{vs.obj, gs.obj, ps.obj, VK_NULL_HANDLE, VK_NULL_HANDLE};
                        const u64 rec = index_probe.addr + index_probes.size() * kIndexProbe;
                        index_probes.push_back({stats.trace_lines.size() - 1, lo <= hi ? lo + base : 1u, lo <= hi ? hi + base : 0u});
                        const VkShaderEXT only[]{index_probe_vs, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE, VK_NULL_HANDLE};
                        BindShaders(cmd, 5, stages, only);
                        vkCmdSetRasterizerDiscardEnable(cmd, VK_TRUE);
                        auto shadow = [&](u32 way, u32 first) {
                            const u64 to = rec + way * 12;
                            vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, 8, &to);
                            vkCmdDrawIndexed(cmd, n, 1, first, (int)base, 0);
                        };
                        vkCmdBindIndexBuffer(cmd, mirror, addr, type), shadow(1, 0);
                        vkCmdBindIndexBuffer(cmd, mirror, window, type), shadow(0, first_index);
                        if (BindIndex2) bind_index(), shadow(2, first_index);  // last, either way: the draw's own binding stays
                        vkCmdSetRasterizerDiscardEnable(cmd, VK_FALSE);
                        BindShaders(cmd, 5, stages, bound);
                        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, 8, &push);
                    }
                } else if (const VkPipeline probe_pl = IndexProbePipeline(raw_state)) {
                    const u64 rec = index_probe.addr + index_probes.size() * kIndexProbe;
                    index_probes.push_back({stats.trace_lines.size() - 1, lo <= hi ? lo + base : 1u, lo <= hi ? hi + base : 0u});
                    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, probe_pl);
                    vkCmdSetRasterizerDiscardEnable(cmd, VK_TRUE);
                    auto shadow = [&](u32 way, u32 first) {
                        const u64 to = rec + way * 12;
                        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, 8, &to);
                        vkCmdDrawIndexed(cmd, n, 1, first, (int)base, 0);
                    };
                    vkCmdBindIndexBuffer(cmd, mirror, addr, type), shadow(1, 0);
                    vkCmdBindIndexBuffer(cmd, mirror, window, type), shadow(0, first_index);
                    if (BindIndex2) bind_index(), shadow(2, first_index);
                    vkCmdSetRasterizerDiscardEnable(cmd, VK_FALSE);
                    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl.main);
                    dyn.pipeline = pl.main;
                    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, 8, &push);
                }
            }
        }
    }
    auto issue = [&] {
        RenderProbe::Scope issue_time(RenderProbe::Issue);
        RenderProbe::Cmd(RenderProbe::DrawCall);
        if (op == 0x2D) vkCmdDraw(cmd, rect_vs ? 4 : b[0], inst, 0, 0);
        else vkCmdDrawIndexed(cmd, op == 0x27 ? b[3] : b[2], inst, first_index, (int)ctx[0x102], 0);
    };
    // The mesh query its dump left for this draw begins here, inside the pass; a predicated draw runs on its query's count.
    if (query_next != ~0u) EndQuery(), BeginMeshQuery();
    const auto pred_q = pred ? mesh.find(pred) : mesh.end();
    if (pred_q != mesh.end()) {
        const VkConditionalRenderingBeginInfoEXT ci{VK_STRUCTURE_TYPE_CONDITIONAL_RENDERING_BEGIN_INFO_EXT, nullptr, cond.buf, (slot * kQueries + pred_q->second) * 4ull};
        BeginConditional(cmd, &ci);
    }
    // Pipeline statistics of every traced draw; samples passed and the texel (which ends the pass) only outside the frame's own
    // occlusion queries: one at a time, begun and ended in one pass.
    const bool probe = stats.trace && probes.size() < kProbes && stat_count < kProbes, probe_px = probe && !query_open && query_on == ~0u;
    const u32 si = probe ? stat_count++ : ~0u;
    if (probe) vkCmdBeginQuery(cmd, q_stat, si, 0);
    if (probe_px) vkCmdBeginQuery(cmd, q_occ, si, VK_QUERY_CONTROL_PRECISE_BIT);
    u32 prof_draw = ~0u;
    if (prof && prof_pass != ~0u) ++prof_rec[prof_pass / 2].x;
    if (prof >= Gow3::LiveGpuProf::kFxNative && ps && prep.particle) {
        prof_draw = ProfBegin({.a = prep.orb_hash, .n = op == 0x2D ? b[0] : op == 0x27 ? b[3] : b[2], .m = inst,
                               .x = u16(fx != nullptr), .kind = Gow3::LiveGpuProf::kFx});
    } else if (prof == 2) {
        u16 ch = 0, bit = 1;
#define PROF_CH(f) ch |= std::memcmp(&prof_before.f, &dyn.f, sizeof(dyn.f)) ? bit : 0, bit <<= 1;
        PROF_CH(pipeline) PROF_CH(shaders) PROF_CH(vp) PROF_CH(sc) PROF_CH(raster) PROF_CH(bias) PROF_CH(depth) PROF_CH(stencil) PROF_CH(blend) PROF_CH(eq) PROF_CH(mask)
        PROF_CH(constants) PROF_CH(index)
#undef PROF_CH
        prof_draw = ProfBegin({.a = (u64)(sh[0x48] | (u64)sh[0x49] << 32) << 8, .b = ps_addr, .n = op == 0x2D ? b[0] : op == 0x27 ? b[3] : b[2], .m = inst,
                               .x = ch, .kind = Gow3::LiveGpuProf::kDraw, .samples = (u8)samples});
    }
    issue();
    if (prof >= 2) ProfEnd(prof_draw);
    // The squaring draw repeats every side effect of the first one: only when depth and stencil stay unwritten.
    if (blend_mode) Note("scaled MIN/MAX blend via fragment interlock");
    else if (color_count && bs.square && (z_write || stencil_eff)) Note("scaled MIN/MAX blend not squared (depth/stencil write)");
    else if (color_count && bs.square) {
        if (caps.path == ShaderPath::Objects || (SetBlendEnable && SetBlendEquation)) {
            changed_n(dyn.blend, bs.square_blend, color_count), changed_n(dyn.eq, bs.square_eq, color_count);
            RenderProbe::Cmd(RenderProbe::Blend, 2);
            SetBlendEnable(cmd, 0, color_count, bs.square_blend);
            SetBlendEquation(cmd, 0, color_count, bs.square_eq);
            issue();
            Note("scaled MIN/MAX blend squared by a second draw");
        } else if (pl.square) {
            RenderProbe::Cmd(RenderProbe::Blend);
            dyn.pipeline = pl.square;
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pl.square);
            if (SetBlendEnable && changed_n(dyn.blend, bs.square_blend, color_count)) SetBlendEnable(cmd, 0, color_count, bs.square_blend);
            if (SetBlendEquation && changed_n(dyn.eq, bs.square_eq, color_count)) SetBlendEquation(cmd, 0, color_count, bs.square_eq);
            issue();
            Note("scaled MIN/MAX blend squared by a second draw");
        } else {
            Note("scaled MIN/MAX square pipeline missing");
        }
    }
    if (pred_q != mesh.end()) EndConditional(cmd);
    // Viewport ∩ scissor: the texels this draw can write.
    const int px0 = std::max(sc.offset.x, (int)std::min(vp.x, vp.x + vp.width)), py0 = std::max(sc.offset.y, (int)std::min(vp.y, vp.y + vp.height));
    const int px1 = std::min((int)(sc.offset.x + sc.extent.width), (int)std::max(vp.x, vp.x + vp.width));
    const int py1 = std::min((int)(sc.offset.y + sc.extent.height), (int)std::max(vp.y, vp.y + vp.height));
    const VkRect2D area = px1 > px0 && py1 > py0 ? VkRect2D{{px0, py0}, {(u32)(px1 - px0), (u32)(py1 - py0)}} : sc;
    if (probe_px) vkCmdEndQuery(cmd, q_occ, si);
    if (probe) vkCmdEndQuery(cmd, q_stat, si);
    if (probe_px) ProbeColor(probe_target, area, si, true);
    else if (probe) probes.push_back({stats.trace_lines.size() - 1, 0, 0, false, si});
    if (!draw_stored.empty()) EndRendering(false), Barrier(cmd);
    else if (blend_mode) EndRendering();
    if (mb_wrote_src) dlaa.mb_src_base = mb_wrote_src, RedirectChanged();
    else if (mb_wrote_out) dlaa.mb_src_base = 0, dlaa.mb_out_base = mb_wrote_out, RedirectChanged();
    else if (!block_now && dlaa.mb_out_base && prep.orb_hash == kMotionBlurCompositeOrbHash && (bc0 >> 30 & 1))
        dlaa.mb_out_base = 0, RedirectChanged();
    if (scene_resolve) {
        float tonemap[8]{};
        bool has_tonemap = false;
        if (dlaa.on && color[1] && prep.consts && ps_const_patches.empty()) {
            const u64 base_off = prep.orb_hash == kSceneResolveOrbHash ? 0x20ull : 0ull;
            size_t off = 0;
            for (const Gcn::Const& c : *prep.consts) {
                const size_t n = (c.hi - c.lo) / 4;
                if (c.buffer && base_off >= c.lo && base_off + 32 <= c.hi) {
                    const size_t at = off + (base_off - c.lo) / 4;
                    if (at + 8 <= ps_table.size()) {
                        std::memcpy(tonemap, ps_table.data() + at, sizeof(tonemap));
                        has_tonemap = tonemap[0] > 0.f && tonemap[2] > 0.f && (tonemap[6] + tonemap[7]) > 0.f &&
                                      std::all_of(std::begin(tonemap), std::end(tonemap), [](float v) { return std::isfinite(v); });
                    }
                    break;
                }
                off += n;
            }
        }
        SceneResolved(*color[0], color[1], resolve_depth, bound_depth, resolve_db_base, gl_clip, has_tonemap ? tonemap : nullptr);
        if (!dlaa.on) SharpenScene(*color[0]);
        // SR: publish this submission's scene bias for its parallel blocks (recorded after this walk) and cache the
        // render size for the next submission's pre-resolve draws. Only when a resolve was recorded (pending set):
        // without an evaluation there is no upscale to compensate.
        if (sr_possible && dlaa.on && !stats.trace && !stats.replay) {
            dlaa.sr_render_size.store(color[0]->w | color[0]->h << 16, std::memory_order_relaxed);
            if (dlaa.pending.scene && (color[0]->w != dlaa.out_w || color[0]->h != dlaa.out_h))
                dlaa.sr_pub_bias_bits.store(std::bit_cast<u32>(dlaa.MipBias(color[0]->w)), std::memory_order_relaxed);
        }
    }
    for (u32 k = 0; k < color_count - u32(object_motion); ++k)  // write back guest attachments only
        if (bs.mask[k] && (ctx[0x318 + k * 15 + 5] & 0x1F) == 8) WriteBackTarget(*color[k], ((ctx[0x319 + k * 15] & 0x7FF) + 1) * 8, area);
    WriteBack();
    Count(stats.draws);
}

// DISPATCH_DIRECT: the CS program with COMPUTE_USER_DATA, outside any rendering; consecutive independent dispatches share
// one write-back barrier pair.
void Renderer::Impl::Dispatch(const u32* b, const CpuRead& cpu) {
    const u64 addr = (u64)(sh[0x20C] | (u64)sh[0x20D] << 32) << 8;
    if (stats.trace)
        stats.trace_lines.push_back(std::format("dispatch {} {} {} threads {} {} {} cs {:x} pm4 {:x}", b[0], b[1], b[2], sh[0x207], sh[0x208], sh[0x209],
                                                addr, (u64)(uintptr_t)(b - 1)));
    if (draw_seq++ > stats.stop) return;
#ifdef GOW3_OFFLINE  // framecap A/B: GOW3_SKIP_CS=<cs address hex> drops that compute shader's dispatches
    if (static const u64 skip_cs = std::getenv("GOW3_SKIP_CS") ? std::strtoull(std::getenv("GOW3_SKIP_CS"), nullptr, 16) : 0; skip_cs && addr == skip_cs) return;
#endif
    fx_grab.dst = 0;
    draw_rts.clear(), reads.clear(), twins.clear(), sr_cs.clear();
    if (!Identify(Gcn::Stage::Compute, addr, &sh[0x240], cpu, sh[0x212], sh[0x213], false, prep))
        return stores.clear(), Count(stats.skipped), Note("dispatch without CS skipped");
    if (!stats.trace && prep.linear_copy && TryLinearCopyDispatch(b, cpu)) return;
    cs_table.clear();
    u64 unused = 0;
    dispatching = true;
    cs_const_patches.clear();
    const_patches = &cs_const_patches;
    const ShaderRef cs = Shader(Gcn::Stage::Compute, addr, &sh[0x240], cpu, sh[0x212], sh[0x213], unused, false, cs_table, 0, true);
    const_patches = nullptr;
    dispatching = false;
    if (!cs) return stores.clear(), Count(stats.skipped), Note("dispatch without CS skipped");
    const u64 n = cs_table.size() * 4, at = TableAt(n, table_align);
    if (at == ~0ull) return stores.clear(), Count(stats.skipped), Note("draw tables full");
    if (n) std::memcpy(TablePtr() + at, cs_table.data(), n);
    if (std::any_of(draw_rts.begin(), draw_rts.end(), [&](auto& u) { return In(hz.w, u.first) || (u.second && In(hz.r, u.first)); })) FlushStores();
    EndRendering();
    if (!cs_const_patches.empty()) ApplyConstPatches(cs_const_patches, at);
    // Buffers the program stores to (format stores): their memory is mapped for the GPU and counts as a GPU write (images over it
    // load it again, the CPU reads it back). Everything before the dispatch finishes first, everything after waits for it.
    const u64 stored = prep.stored;
    if (stored) {
        if (cs_const_patches.empty()) Barrier(cmd);
        for (u32 k = 0; k < prep.fdesc.size(); ++k) {
            const u32* v = stored >> k & 1 ? prep.fdesc[k] : nullptr;
            if (!v) continue;
            const u64 lo = (u64)(v[1] & 0xFFFF) << 32 | v[0], stride = v[1] >> 16 & 0x3FFF, hi = lo + std::min<u64>(stride ? stride * v[2] : v[2], 1ull << 30);
            if (hi <= lo || hi > mirror_size) continue;
            BindPages(lo, hi);
            PushWrite({lo, hi, std::atomic_ref(write_seq).fetch_add(1) + 1, nullptr});
        }
    }
    // Targets stored to through their twin (TargetTexture): the twin holds the target while the program runs (it may load
    // what it does not store), then the target takes it back.
    std::sort(twins.begin(), twins.end()), twins.erase(std::unique(twins.begin(), twins.end()), twins.end());
    auto twin_copies = [&](bool back) {
        if (!back || !stored) Barrier(cmd);
        for (const Target* t : twins) {
            const VkImageCopy ic{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, {t->w, t->h, 1}};
            vkCmdCopyImage(cmd, back ? t->storage_copy.img : t->t.img, VK_IMAGE_LAYOUT_GENERAL, back ? t->t.img : t->storage_copy.img,
                           VK_IMAGE_LAYOUT_GENERAL, 1, &ic);
            if (back) Add(hz.w, t->t.img);
        }
        if (!back) Barrier(cmd);
    };
    // SR: compute on a redirected flip buffer works on its guest-size image (integer texel coordinates): the display
    // target scaled into it before, and back after when the dispatch stores to it.
    auto sr_sync = [&](bool back) {
        Barrier(cmd);
        for (auto [t, st] : sr_cs) {
            const Target* disp = RedirectedRead(t->base);
            if ((back && !st) || !disp) continue;
            if (TexelBytes(t->fmt) != TexelBytes(disp->fmt)) { Note("SR dispatch: display/guest texel sizes differ, no sync"); continue; }
            const Target& s = back ? *t : *disp;
            const Target& d = back ? *disp : *t;
            const VkImageBlit blit{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int)s.w, (int)s.h, 1}},
                                   {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int)d.w, (int)d.h, 1}}};
            vkCmdBlitImage(cmd, s.t.img, VK_IMAGE_LAYOUT_GENERAL, d.t.img, VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_LINEAR);
            Add(hz.w, d.t.img);
        }
        if (!back) Barrier(cmd);
    };
    if (!sr_cs.empty()) {
        std::sort(sr_cs.begin(), sr_cs.end()), sr_cs.erase(std::unique(sr_cs.begin(), sr_cs.end()), sr_cs.end());
        sr_sync(false);
    }
    if (!twins.empty()) twin_copies(false);
    for (auto [img, store] : draw_rts) Add(store ? hz.w : hz.r, img);
    Push push{};
    std::copy_n(&sh[0x240], 16, push.user[0]);
    const VkDescriptorSet sets[2]{set, table_sets[slot]};
    const u32 offsets[2]{(u32)at, 0};
    vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, layout, 0, 2, sets, 2, offsets);
    vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, sizeof(push), &push);
    dyn.push = push, dyn.pushed = true;  // shared with the graphics draws
    if (caps.path == ShaderPath::Objects) {
        const VkShaderStageFlagBits stage = VK_SHADER_STAGE_COMPUTE_BIT;
        BindShaders(cmd, 1, &stage, &cs.obj);
    } else {
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, cs.pl);
    }
    const u32 prof_cs = prof ? ProfBegin({.a = addr, .n = b[0], .m = b[1], .x = (u16)b[2], .kind = Gow3::LiveGpuProf::kDispatch}) : ~0u;
    vkCmdDispatch(cmd, b[0], b[1], b[2]);
    ProfEnd(prof_cs);
    // Use the constants actually sent to the copy shader. GPU-patched constants have no reliable CPU bounds.
    if (particle_half && prep.linear_copy && cs_const_patches.empty() && prep.desc.size() == 2 && prep.desc[0] && prep.desc[1] &&
        (*prep.slots)[0].kind == Gcn::SlotKind::Texture && (*prep.slots)[1].kind == Gcn::SlotKind::Storage &&
        !prep.consts->empty() && prep.consts->front().buffer && !prep.consts->front().lo && prep.consts->front().hi >= 24 &&
        b[2] == 1 && sh[0x207] == 8 && sh[0x208] == 8 && sh[0x209] == 1) {
        const u32* c = cs_table.data();
        if (c[4] && c[5] && c[4] <= 16384 && c[5] <= 16384 && (c[4] + 7) / 8 == b[0] && (c[5] + 7) / 8 == b[1])
            fx_grab = {prep.desc[0][0], prep.desc[1][0], c[2], c[3], c[4], c[5], c[0], c[1]};
    }
    if (stored) Barrier(cmd);
    if (!twins.empty()) twin_copies(true);
    if (!sr_cs.empty()) sr_sync(true);
    if (stats.trace && stats.probe_rect_enable && probes.size() < kProbes) {
        const Target* rt = !twins.empty() ? twins.front() : nullptr;
        if (!rt) {
            for (auto [img, store] : draw_rts) {
                if (!store) continue;
                for (const auto& [k, t] : targets)
                    if (t.t.img == img && !t.depth) { rt = &t; break; }
                if (rt) break;
            }
        }
        if (rt) {
            stats.trace_lines.back() += std::format(" rt {:x}", rt->base);
            ProbeColor(rt, VkRect2D{{0, 0}, {rt->w, rt->h}}, ~0u, false);
        }
    }
    for (const auto& s : stores)
        pend_lo = std::min(pend_lo, s.first->base), pend_hi = std::max(pend_hi, s.first->base + s.first->size);
    pend_stores.insert(pend_stores.end(), stores.begin(), stores.end()), stores.clear();
    pend_reads.insert(pend_reads.end(), reads.begin(), reads.end());
    disp_pending = true;
    Count(stats.dispatches);
}

// ---- Parallel recording, retirement and submission ----

VkCommandBuffer Renderer::Impl::BeginSecondary(u32 rec) {
    fx_depth.source = VK_NULL_HANDLE, fx_grab.dst = 0;
    Recorder& w = recorders[rec];
    if (w.used[slot] == w.cbs[slot].size()) {
        VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO, nullptr, w.pool[slot], VK_COMMAND_BUFFER_LEVEL_SECONDARY, 1};
        vkAllocateCommandBuffers(dev, &ai, &w.cbs[slot].emplace_back());
    }
    const VkCommandBuffer c = w.cbs[slot][w.used[slot]++];
    VkCommandBufferInheritanceInfo ii{VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO};
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT, &ii};
    vkBeginCommandBuffer(c, &bi);
    vkCmdBindDescriptorSets(c, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 0, 1, &set, 0, nullptr);
    dyn = {}, rendering = false, cmd_had_depth = false;
    return c;
}

VkCommandBuffer Renderer::Impl::Secondary(u32 rec) {
    hz.Reset(), pass_w.clear();
    return BeginSecondary(rec);
}

void Renderer::Impl::RotateCmdBuffer() {
    if (split_block) {
        TempLabelEnd(cmd);
        vkEndCommandBuffer(cmd);
        split_block->prior_cbs.push_back(cmd);
        cmd = BeginSecondary(split_rec);
        split_block->cb = cmd;
        if (temp_label_begin) TempLabel(cmd, split_block->serial ? "serial" : "block");
    } else {
        vkEndCommandBuffer(cmd);
        vkCmdExecuteCommands(primary, 1, &cmd);
        cmd = BeginSecondary(split_rec);
    }
}

// Takes the parallel blocks not yet taken, any order: each from its registers, seeing the GPU writes before its cut.
void Renderer::Impl::RecordBlocks(u32 rec) {
    std::unordered_map<const GuestTex*, u64> synced;
    in_worker = true, synced_here = &synced;
    for (size_t k; (k = next_block++) < blocks.size();) {
        Block& b = blocks[k];
        if (b.serial) continue;
        ClearOwnWrites();
        const auto t = std::chrono::steady_clock::now();
        cmd = Secondary(rec), LoadRegs(block_regs[b.regs]), horizon = b.horizon, synced.clear(), block_now = split_block = &b, split_rec = rec, block_discovered = false;
        if (temp_label_begin) TempLabel(cmd, std::format("block {} draws {}", k, b.draws).c_str());
        TempCheck(cmd, 2, k);
        if (b.copy.second) CopyQueries(b.copy);
        Walk(chain_now, b.from, b.to, [&](u32 op, const u32* p, size_t si, size_t i) {
            if (op == 0x27 || op == 0x2D || op == 0x35) {
                if (!std::binary_search(skipped_draws.begin(), skipped_draws.end(), Pos{si, i}))
                    walk_seg = si, walk_pos = i, Draw(op, p, *cpu_now);
            } else if (op == 0x46 && MeshDump(p)) MeshQuery(p, true);
        });
        // A pass still open ends without its barrier: Submit orders it against the next block.
        if (rendering) b.open = true, b.tail.depth = bound_depth, std::copy(bound_color, bound_color + 8, b.tail.color);
        EndRendering(false);
        SaveHazards(b);
        block_now = split_block = nullptr;
        TempLabelEnd(cmd);
        vkEndCommandBuffer(cmd);
        b.cb = cmd;
        b.us = std::chrono::duration<double, std::micro>(std::chrono::steady_clock::now() - t).count();
        if (RenderProbe::current) {
            auto& p = *RenderProbe::current;
            ++p.blocks, p.block_ns += u64(b.us * 1000);
#ifdef _WIN32
            const auto cpu = GetCurrentProcessorNumber();
#else
            const auto cpu = static_cast<unsigned>(sched_getcpu());
#endif
            if (cpu < 64) p.cpu_mask |= 1ull << cpu;
        }
        if (!own_writes.empty()) b.writes = std::move(own_writes), ClearOwnWrites();
    }
    AddCounts();
    ClearOwnWrites(), in_worker = false, synced_here = nullptr, horizon = ~size_t(0);
}

std::function<void()> Renderer::Impl::PublishFlightLocked() {
    if (flight.published) return {};
    flight.published = true;
    flight.query_counts.assign(flight.queries, 0);
    if (flight.queries)
        vkGetQueryPoolResults(dev, query_pool[flight.slot], 0, flight.queries, flight.queries * 8,
                              flight.query_counts.data(), 8, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
    if (!flight.replay && readback)
        for (size_t k = 0; k < std::min(flight.query_blocks.size(), flight.query_counts.size()); ++k) {
            const u64 block[16]{1, flight.query_counts[k] + 1};  // 8 {begin, end} pairs: one count, nonzero once written
            readback(flight.query_blocks[k], block, sizeof(block));
        }
    flight.rb_hashes.clear();
    if (!flight.replay && readback)
        for (const VkBufferCopy& c : flight.back) {
            const u8* p = flight.rb.ptr + c.dstOffset;
            for (u64 o = 0; o < c.size;) {
                const u64 n = std::min<u64>(0x1000 - ((c.srcOffset + o) & 0xFFF), c.size - o);
                flight.rb_hashes.push_back({c.srcOffset + o, n, readback(c.srcOffset + o, p + o, n)});
                o += n;
            }
        }
    return std::exchange(flight.on_retired, {});
}

void Renderer::Impl::PublishFlight(u64 target) {
    std::function<void()> cb;
    {
        std::scoped_lock lk(flight_publish_lock);
        if (!flight.busy || flight.published || flight.timeline_val != target) return;
        cb = PublishFlightLocked();
    }
    if (cb) cb();
}

void Renderer::Impl::Retire() {
    if (!flight.busy) {
        DrainRetiredElements();
        std::function<void()> cb;
        {
            std::scoped_lock lk(flight_publish_lock);
            cb = std::exchange(flight.on_retired, {});
        }
        if (cb) cb();
        return;
    }
    const auto temp_t0 = DiagNow();
    temp_call = "fence", TempLost("fence", vkWaitForFences(dev, 1, &flight.fence, VK_TRUE, ~0ull)), temp_call = nullptr;
    if (temp_lost.load(std::memory_order_relaxed)) {
        std::function<void()> cb;
        {
            std::scoped_lock lk(flight_publish_lock);
            flight.busy = false, flight.timeline_val = 0, flight.published = true;
            flight.query_blocks.clear();
            cb = std::exchange(flight.on_retired, {});
        }
        if (cb) cb();
        return;
    }
    GOW3_DIAG temp_fence_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - temp_t0).count();
    vkResetFences(dev, 1, &flight.fence);
    std::function<void()> cb;
    {
        std::scoped_lock lk(flight_publish_lock);
        cb = PublishFlightLocked();
        flight.busy = false, flight.timeline_val = 0;
    }
    if (cb) cb();
    DrainRetiredElements();
    // The mirror already holds these bytes: the same guest bytes offered again are not uploaded.
    for (const auto& h : flight.rb_hashes) {
        WrittenSlot(h.addr, h.size) = h.hash;
        if (h.size != 0x1000 && h.addr >> 12 < kPieces)
            if (u64& page = written[h.addr >> 12]) page += 2;
        InvalidateBlocks(h.addr);
    }
    flight.rb_hashes.clear();
    flight.query_blocks.clear();
    // The retired frame's exploded vertices and their loads {pc, address / 4, value, who wrote the address (1 this frame's
    // GPU, 2 the next frame's GPU, 4 this frame's mirror upload, 8 the next frame's), the bytes this frame's upload and
    // the next frame's put there}.
    const auto staged = [](const std::vector<Pending>& v, const std::vector<Buffer>& st, u64 a, u32& out) {  // the last upload of a
        for (size_t i = v.size(); i--;)
            if (a - v[i].addr < v[i].size && v[i].chunk < st.size()) return std::memcpy(&out, st[v[i].chunk].ptr + v[i].src + (a - v[i].addr), 4), true;
        return false;
    };
    const auto gpu_wrote = [](const std::vector<VkBufferCopy>& v, u64 a) { return std::any_of(v.begin(), v.end(), [&](const VkBufferCopy& c) { return a - c.srcOffset < c.size; }); };
    for (u32 k = 0, s = flight.slot; boom_on && k < boom_used[s]; ++k)
        if (u32* b = (u32*)(boom_buf.ptr + ((u64)s * kBoomDraws + k) * kBoomRec); b[0]) {
            const float* f = (const float*)(b + 4);
            std::vector<u32> loads;
            for (u32 j = 0; j < std::min(b[2], kBoomLoads); ++j) {
                const u64 a = (u64)b[8 + kBoomLoads + j] << 2;
                u32 mine = 0, next = 0;
                const bool by_mine = staged(boom_up[s], flight.stage, a, mine), by_next = staged(boom_up[slot], stage, a, next);
                loads.insert(loads.end(), {b[8 + j], b[8 + kBoomLoads + j], b[8 + 2 * kBoomLoads + j],
                                           u32(gpu_wrote(flight.back, a) | gpu_wrote(back, a) << 1 | by_mine << 2 | by_next << 3), mine, next});
            }
            const BoomDraw& m = boom_meta[s][k];
            std::string bank = " user";  // the vertex stage's user data, then the constant bank's nonzero dwords (index=value)
            for (u32 v : m.user) bank += std::format(" {:x}", v);
            bank += "; consts";
            for (u32 j = 0; j < kBoomConsts; ++j)
                if (const u32 v = b[8 + 3 * kBoomLoads + j]) bank += std::format(" {}={:x}", j, v);
            stats.boom.push_back({m.vs ^ m.ps * 0x9E3779B97F4A7C15ull ^ (u64)m.vertices << 1,
                                  std::format("Exploded vertices: frame {} vs {:x} ps {:x}, {} vertices drawn: {} exploded, first #{} {}({:g} {:g} {:g} {:g}), {} loads{}",
                                              flight.frame, m.vs, m.ps, m.vertices, b[0], b[1], b[3] ? std::format("param {} ", b[3] - 1) : "", f[0], f[1], f[2], f[3], b[2], bank),
                                  std::move(loads)});
            std::memset(b, 0, kBoomRec);
        }
    flight.back.clear(), flight.back_ranges.clear();
    if (u64 q[6]; temp_qp && vkGetQueryPoolResults(dev, temp_qp, flight.slot * 6, 6, sizeof(q), q, 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS)
        for (int k = 0; k < 4; ++k) stats.temp_ms[8 + k] = (q[k + 1 + (k > 0)] - q[k + (k > 0)]) * tick_ms;
    if (flight.prof) {
        const u32 n = std::min(flight.prof_n, kProfQueries - 4);  // pairs claimed past the pool wrote nothing
        static thread_local std::vector<u64> ts;
        ts.resize(3 + n);
        const bool ok = vkGetQueryPoolResults(dev, prof_pool, flight.prof_base, (u32)ts.size(), ts.size() * 8, ts.data(), 8, VK_QUERY_RESULT_64_BIT) == VK_SUCCESS;
        Gow3::LiveGpuProf::Publish(flight.frame, ok, ts.data(), flight.prof_rec.data(), n / 2, tick_ms, flight.prof);
    }
}

void Renderer::Impl::WaitDeviceIdle() {
    // The transfer queue uses either own_xfer_lock or queue_lock.
    std::scoped_lock lock(*queue_lock, own_xfer_lock, rbq_lock);
    std::unique_lock<std::mutex> present_lock;
    if (presentation) present_lock = std::unique_lock(presentation->present_mutex);
    vkDeviceWaitIdle(dev);
}

VkResult Renderer::WaitQueuesIdle() {
    Impl& r = *d;
    VkResult worst = VK_SUCCESS;
    const auto idle = [&](VkQueue q, std::mutex& lock) {
        if (!q) return;
        std::scoped_lock guard(lock);
        if (const VkResult result = vkQueueWaitIdle(q); result < worst) worst = result;
    };
    idle(r.queue, *r.queue_lock);
    if (r.xfer != r.queue) idle(r.xfer, *r.xfer_lock);
    idle(r.rbq, r.rbq_lock);
    return worst;
}

bool Renderer::Retired() {
    if (d->flight.busy) {
        const VkResult status = vkGetFenceStatus(d->dev, d->flight.fence);
        if (status == VK_ERROR_DEVICE_LOST) {
            d->TempLost("fence status", status);
            std::function<void()> cb;
            {
                std::scoped_lock lk(d->flight_publish_lock);
                d->flight.busy = false, d->flight.timeline_val = 0, d->flight.published = true;
                d->flight.query_blocks.clear();
                cb = std::exchange(d->flight.on_retired, {});
            }
            if (cb) cb();
        } else if (status == VK_SUCCESS) {
            d->boom_up[d->slot].clear(), d->Retire();  // the next frame's uploads (BOOM's "next"): not staged yet
        }
    }
    return !d->flight.busy;
}

void Renderer::SetFenceReady(std::function<void()> on_ready) {
    std::scoped_lock lk(d->retire_lock);
    d->fence_ready = std::move(on_ready);
}

bool Renderer::HasTimelineWaiter() const { return d->timeline != VK_NULL_HANDLE; }

void Renderer::DeferRetirement(std::function<void()> on_retired) {
    if (!on_retired) return;
    {
        std::scoped_lock lk(d->flight_publish_lock);
        if (d->flight.busy && !d->flight.published) {
            if (d->flight.on_retired) {
                auto prev = std::move(d->flight.on_retired);
                d->flight.on_retired = [p = std::move(prev), n = std::move(on_retired)]() mutable { p(); n(); };
            } else {
                d->flight.on_retired = std::move(on_retired);
            }
            return;
        }
    }
    on_retired();
}

void Renderer::Submit(std::span<const Segment> chain, const CpuRead& cpu, std::span<const std::pair<u64, u64>> deferred,
                      const std::function<void()>& staged) {
    Impl& r = *d;
    if (r.temp_lost.load(std::memory_order_relaxed)) {
        r.Retire();
        if (staged) staged();
        return;
    }
    r.prof = r.prof_pool ? Gow3::LiveGpuProf::Level() : 0;
    const int particles = Gow3::LiveGpuProf::ParticleMode();
    r.particle_half = (particles & 1) != 0;
#ifdef GOW3_OFFLINE
    if (r.fx_ablate == "native") r.particle_half = false;
#endif
    if (particles >= 2 && r.prof_pool) r.prof = r.particle_half ? Gow3::LiveGpuProf::kFxHalf : Gow3::LiveGpuProf::kFxNative;
    r.skip_motion_blur = !Gow3::Extras::Enabled(Gow3::Extras::Toggle::MotionBlur);
    r.skip_dof_spartan = !Gow3::Extras::Enabled(Gow3::Extras::Toggle::DepthOfField);
    r.mb_seen_blur = false;
    r.skipped_draws.clear();
    r.orb_hash_cache.clear();
    // The deferred spans out to whole pages (the game's arenas are 128-byte aligned), merged where they meet, as far as the
    // recording threads' bitmaps reach (any other span is staged whole after recording).
    std::vector<std::pair<u64, u64>> spans;
    for (auto [lo, hi] : deferred) spans.push_back({lo & ~0xFFFull, (hi + 0xFFF) & ~0xFFFull});
    std::sort(spans.begin(), spans.end());
    r.deferred_n = 0;
    for (u64 word = 0; auto [lo, hi] : spans) {
        Impl::Deferred* s = r.deferred_n && lo <= r.deferred[r.deferred_n - 1].hi ? &r.deferred[r.deferred_n - 1] : nullptr;
        const Impl::Deferred next = s ? Impl::Deferred{s->lo, std::max(s->hi, hi), s->word} : Impl::Deferred{lo, hi, word};
        const u64 end = next.word + ((next.hi - next.lo + (64 << 9) - 1) >> 15);
        if (end > Impl::kDeferredWords || (!s && r.deferred_n == std::size(r.deferred))) continue;
        (s ? *s : r.deferred[r.deferred_n++]) = next, word = end;
    }
    r.marked_lo = r.deferred_n ? r.deferred[0].lo : 0, r.marked_hi = r.deferred_n ? r.deferred[r.deferred_n - 1].hi : 0;
    const auto t_begin = DiagNow();  // the clocks of this function are diagnostics: none is read outside a debug run
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO, nullptr, VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT};
    vkResetCommandBuffer(r.primary, 0);
    vkBeginCommandBuffer(r.primary, &bi);
    r.fx_depth.source = VK_NULL_HANDLE, r.fx_grab.dst = 0;
    r.cmd = r.primary, r.tables_used = 0, r.draw_seq = 0, r.dyn = {}, r.lin_syncs.clear(), r.stage_sends.clear(), Impl::hz.Reset(), Impl::pass_w.clear();
    Impl::cmd_had_depth = false, Impl::split_block = nullptr, Impl::split_rec = 0;
    for (auto& w : r.recorders) vkResetCommandPool(r.dev, w.pool[r.slot], 0), w.used[r.slot] = 0;
    ++r.frame;
    GOW3_DIAG Impl::temp_bars[0] = Impl::temp_bars[1] = 0;
    GOW3_DIAG temp_bind_frame.store(r.frame, std::memory_order_relaxed);
    GOW3_DIAG {  // fault diagnostics: the tool layers' own large buffers, as they come and go
        static size_t seen = 0;
        std::vector<std::string> made;
        {
            std::scoped_lock bl(temp_bind_lock);
            for (; seen < temp_binds.size(); ++seen)
                if (const TempBinding& b = temp_binds[seen]; b.who.find("WarpViz") != std::string::npos)
                    made.push_back(std::format("TEMP layer buffer {} type {} [{:#x}, {:#x}) size {:#x} at frame {} tid {} by '{}'", b.bound ? "bind" : "UNBIND", b.type,
                                               b.base, b.base + b.size, b.size, b.frame, b.tid, b.who));
        }
        for (const auto& s : made) r.Note(s);
    }
    if (r.temp_qp) vkResetQueryPool(r.dev, r.temp_qp, r.slot * 6, 6);  // GPU timestamps: the pool exists only in a debug run
    if (r.slot_rays[r.slot]) vkResetQueryPool(r.dev, r.query_pool[r.slot], 0, r.slot_rays[r.slot]);
    if (r.slot_mesh[r.slot] > Impl::kRays) vkResetQueryPool(r.dev, r.query_pool[r.slot], Impl::kRays, r.slot_mesh[r.slot] - Impl::kRays);
    r.slot_rays[r.slot] = 0, r.slot_mesh[r.slot] = Impl::kRays, r.query_blocks.clear();
    for (auto& w : r.query_begun) w.store(0, std::memory_order_relaxed);
    r.mesh.clear(), r.mesh_copied = Impl::query_seq = Impl::kRays, Impl::query_next = Impl::query_on = ~0u, Impl::pred = 0;
    auto temp_ts = [&](VkCommandBuffer c, u32 k) { if (r.temp_qp) vkCmdWriteTimestamp2(c, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, r.temp_qp, r.slot * 6 + k); };
    // After an overflow, the longest age that frees an eighth of the full array (age 1 keeps only what the frame that
    // overflowed used: Rage of Sparta's grab passes overflowed the storage array every ~50 frames, and age 1 re-uploaded
    // the ~240 textures used every few frames at once). Their images go later (Reap). Under memory pressure, textures unused
    // for a few frames go now: a failed allocation skips its texture, upload or copy (stale or garbage images).
    if (!r.stats.replay) {
        if (const u32 pressed = r.PressureAge(); r.frame % 64 == 0 || r.evict_soon || pressed)
            Impl::Stalled(r.stall_evicts, r.stall_evict_ns, [&] {
                if (!r.evict_soon) return r.EvictTextures(pressed ? pressed : 64, false, pressed != 0);
                const u32 cap = r.evict_binding >= kStorageBinding ? kStorage : kTextures;
                if (r.free_elements[r.evict_binding].size() < cap / 8)
                    for (u32 age : {16u, 4u, 1u})
                        if (r.EvictTextures(age), r.free_elements[r.evict_binding].size() >= cap / 8) break;
                if (pressed) r.EvictTextures(pressed, false, true);
            }), r.evict_soon = false;
        if (r.frame % (r.Pressed() ? 32 : 128) == 0) Impl::Stalled(r.stall_evicts, r.stall_evict_ns, [&] { r.CompactImageBlocks(); });
    }
    if (r.regrow) Impl::Stalled(r.stall_evicts, r.stall_evict_ns, [&] { r.Regrow(); });
    if (r.smaa.want.load(std::memory_order_relaxed) != r.smaa.size) r.ResizeSmaa();
    if (const u32 want = Gow3::Extras::Sharpness() ? r.rcas.want.load(std::memory_order_relaxed) : 0; want != r.rcas.size) r.ResizeRcas(want);
    r.sr_serial = r.threads.empty() || r.stats.trace;
    if (r.dlaa.on) r.BeginDlaaFrame();
    if (r.sr_possible) {
        r.dlaa.sr_pub_bias_bits.store(0, std::memory_order_relaxed);  // this submission publishes its SR bias at its resolve, if any
        r.ClearDisplayRedirect();
    }
    if (r.stats.trace) r.BeginTraceProbes();
    // Guest ranges the CPU wrote since the last frame, and the last frame's GPU writes: textures over them are uploaded again.
    r.dirty.clear();
    for (auto& p : r.pending) r.dirty.push_back({p.addr, p.addr + p.size});
    r.dirty.insert(r.dirty.end(), deferred.begin(), deferred.end());  // staged after recording: as written by the CPU
    if (Impl::temp_copylog) std::fprintf(stderr, "COPY frame %u\n", r.frame);
    for (auto& w : r.gpu_writes)  // left in their image: the newest per image and range (subsuming smaller heights of the same image)
        if (w.lazy) {
            std::erase_if(r.lazy_writes, [&](const Impl::GpuWrite& x) {
                return x.lo == w.lo && (x.by == w.by || (x.by && w.by && x.by->t.img == w.by->t.img && x.hi <= w.hi));
            });
            r.lazy_writes.push_back(w);
        }
    r.last_writes.swap(r.gpu_writes);
    r.last_writes_lo = r.gpu_writes_lo, r.last_writes_hi = r.gpu_writes_hi;
    r.ClearGpuWrites(), r.frame_seq = r.write_seq;
    std::sort(r.dirty.begin(), r.dirty.end());
    size_t merged = 0;  // disjoint ranges: Texture() looks only at the last one starting below its end
    for (auto& d : r.dirty)
        if (merged && d.first <= r.dirty[merged - 1].second) r.dirty[merged - 1].second = std::max(r.dirty[merged - 1].second, d.second);
        else r.dirty[merged++] = d;
    r.dirty.resize(merged);
    if (!r.lazy_writes.empty() && !r.dirty.empty()) {
        std::erase_if(r.lazy_writes, [&](const Impl::GpuWrite& w) {
            auto it = std::upper_bound(r.dirty.begin(), r.dirty.end(), std::pair{w.lo, ~0ull});
            if (it == r.dirty.begin() || std::prev(it)->second < w.hi) return false;
            if (w.by && w.by->surf) w.by->surf->foreign = true;
            return true;
        });
    }
    r.UpdateLazyBounds();
    for (auto [lo, hi] : r.dirty) r.MarkStaged(lo, hi);
    for (const auto& w : r.last_writes)
        if (!w.lazy && !w.by) r.MarkStaged(w.lo, w.hi);
    // Targets whose memory the CPU rewrote, and single-sampled ones a texture's storage write went over: textures again
    // until drawn again (`rendered` ~0u). A base leaves `target_at` with its last drawn target.
    if (!r.target_at.empty() && (!r.dirty.empty() || !r.last_writes.empty())) {
        bool stale = false;
        std::erase_if(r.target_at, [&](u64 base) {
            const auto d = std::upper_bound(r.dirty.begin(), r.dirty.end(), std::pair{base + 1, 0ull});
            const bool cpu = d != r.dirty.begin() && std::prev(d)->second > base;
            if (!cpu && std::none_of(r.last_writes.begin(), r.last_writes.end(), [&](const Impl::GpuWrite& w) { return w.by && w.lo <= base && w.hi > base; }))
                return false;
            bool drawn = false;
            r.TargetsAt(base, [&](Impl::Target& t) {
                if (cpu || t.samples == 1) stale |= std::atomic_ref(t.rendered).exchange(~0u, std::memory_order_relaxed) != ~0u;
                else drawn |= std::atomic_ref(t.rendered).load(std::memory_order_relaxed) != ~0u;
            });
            return !drawn;
        });
        if (stale) std::atomic_ref(r.epoch).fetch_add(1, std::memory_order_release);
    }
    r.Send();
    if (Impl::boom_on) {
        r.boom_snap.clear();
        for (const auto& p : r.pending) r.boom_snap.push_back({p.addr, p.addr + p.size, r.stage[p.chunk].ptr + p.src});
        std::sort(r.boom_snap.begin(), r.boom_snap.end(), [](const auto& x, const auto& y) { return x.lo < y.lo; });
    }
    // Draw tables and texture uploads are collected while recording; mirror upload, table copy and texture uploads run
    // first, in their own command buffer.
    std::map<u32, std::pair<u32, std::string>> unhandled;
    r.walk_chain = chain, r.discovered = false, r.effects.clear(), r.effects_whole = true;
    const auto temp_setup = DiagNow();
    const Impl::Pos end{chain.size(), 0};
    std::chrono::steady_clock::time_point temp_walked{}, temp_recorded{};
    const auto saved_regs = r.stats.replay ? std::make_unique<Impl::Regs>() : nullptr;
    if (saved_regs) Impl::SaveRegs(*saved_regs);
    if (r.threads.empty() || r.stats.trace) {  // serial: everything in the primary (or secondary CBs when rotating after depth)
        if (r.caps.reset_cmd_after_depth) r.cmd = r.Secondary(0), Impl::split_block = nullptr, Impl::split_rec = 0;
        else vkCmdBindDescriptorSets(r.cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, r.layout, 0, 1, &r.set, 0, nullptr);
        r.Walk(chain, {0, 0}, end, [&](u32 op, const u32* b, size_t si, size_t i) {
            if (Impl::Effect(op)) r.Collect(op, b);
            switch (op) {
            case 0x27:
            case 0x2D:
            case 0x35:
                if (r.ShouldSkipMotionBlur(cpu)) {
                    r.Count(r.stats.skipped);
                    break;
                }
                if (const auto c = r.CopyRange(); c.second) r.CopyQueries(c);
                r.RegisterStencil();
                r.walk_seg = si, r.walk_pos = i, r.Draw(op, b, cpu);
                break;
            case 0x15: r.walk_seg = si, r.walk_pos = i, r.Dispatch(b, cpu); break;
            case 0x46:
                if (const u64 q = r.QueryBlock(b)) {
                    r.Query(q);
                    break;
                }
                if (r.MeshDump(b)) {
                    r.MeshQuery(b, true);
                    break;
                }
                [[fallthrough]];
            default:
                if (r.stats.trace) {  // packets not executed: count, and where memory writers aim
                    auto& [count, dsts] = unhandled[op];
                    ++count;
                    if (dsts.size() < 160 && (op == 0x50 || op == 0x37))
                        dsts += std::format(" {:x}", op == 0x50 ? (u64)b[3] | (u64)(b[4] & 0xFFFF) << 32 : (u64)b[1] | (u64)(b[2] & 0xFFFF) << 32);
                    if (dsts.size() < 400 && op == 0x3C)  // where the waits sit (next draw) and on what
                        dsts += std::format(" [before draw {} {} {:x} fn {} ref {:x} mask {:x}]", r.stats.trace_lines.size(), b[0] >> 4 & 1 ? "mem" : "reg",
                                            (u64)(b[1] & ~3u) | (u64)b[2] << 32, b[0] & 7, b[3], b[4]);
                }
                break;
            }
        });
        if (r.query_open) r.Query(8);
        r.FlushStores(), r.EndRendering();
        if (r.caps.reset_cmd_after_depth) {
            vkEndCommandBuffer(r.cmd);
            vkCmdExecuteCommands(r.primary, 1, &r.cmd);
            r.cmd = r.primary;
        }
        Impl::Barrier(r.primary);  // the next frame starts after this one
    } else {
        // Parallel: this walk applies the registers, records itself dispatches, draws to linear targets (the GPU writes
        // that order what follows) and the queries the CPU reads with their draws (both ends in one command buffer), and
        // cuts the draws between them into blocks of about a quarter of a thread's share of the last frame's cost (64
        // draws without one), preferably where the attachments change; the blocks are recorded by every thread, this one
        // included.
        r.blocks.clear(), r.chain_now = chain, r.cpu_now = &cpu;
        const u32 last = (u32)r.recorders.size() - 1;
        const double share = r.last_total > 0 ? r.last_total / (r.recorders.size() * 4) : 64;
        u64 parallel = 0, pass = ~0ull;
        u32 nregs = 0;  // parallel blocks opened
        size_t ci = 0;
        double cost = 0;
        auto end_serial = [&] {
            r.FlushStores(), r.EndRendering(false), Impl::SaveHazards(r.blocks.back()), r.TempLabelEnd(r.cmd), vkEndCommandBuffer(r.cmd);
            r.blocks.back().cb = r.cmd, Impl::split_block = nullptr;
        };
        auto open = [&](Impl::Pos at, bool serial) {
            if (!r.blocks.empty()) {
                r.blocks.back().to = at;
                if (r.blocks.back().serial) end_serial();
            }
            Impl::Block& b = r.blocks.emplace_back();
            b.from = at, b.to = end, b.serial = serial, b.horizon = r.gpu_writes.size();
            if (serial) {
                b.cb = r.cmd = r.Secondary(last), Impl::split_block = &b, Impl::split_rec = last;
                r.TempLabel(r.cmd, "serial"), r.TempCheck(r.cmd, 3, r.blocks.size() - 1);
            } else {
                if (b.regs = nregs++; b.regs == r.block_regs.size()) r.block_regs.emplace_back();
                Impl::SaveRegs(r.block_regs[b.regs]);
            }
        };
        auto linear = [&] {  // a written color target with CB tile index 8 (WriteBackTarget)
            for (u32 k = 0; k < 8 && (r.ctx[0x202] >> 4 & 7) == 1; ++k)
                if (r.ctx[0x318 + k * 15] && r.ctx[0x1C5] >> (4 * k) & 0xF && r.ctx[0x08E] >> (4 * k) & 0xF && (r.ctx[0x318 + k * 15 + 5] & 0x1F) == 8)
                    return true;
            return false;
        };
        auto storage_draw = [&] {
            if (!r.has_storage_draw_progs.load(std::memory_order_relaxed)) return false;
            const u64 vs_a = (u64)(r.sh[0x48] | (u64)r.sh[0x49] << 32) << 8;
            const u64 ps_a = (u64)(r.sh[0x08] | (u64)r.sh[0x09] << 32) << 8;
            return r.storage_draw_progs.contains(ps_a ^ (vs_a * 0x9E3779B97F4A7C15ull));
        };
        r.Walk(chain, {0, 0}, end, [&](u32 op, const u32* b, size_t si, size_t i) {
            if (Impl::Effect(op)) return r.Collect(op, b);
            const bool draw = op == 0x27 || op == 0x2D || op == 0x35;
            if (draw && r.ShouldSkipMotionBlur(cpu)) {
                r.skipped_draws.push_back({si, i});
                r.Count(r.stats.skipped);
                return;
            }
            if (draw) r.RegisterStencil();
            const u64 query = op == 0x46 ? r.QueryBlock(b) : 0;
            if (op == 0x46 && r.MeshDump(b)) {
                if (r.blocks.empty() && Impl::query_next != ~0u) open({si, i}, true);  // an empty query before the first draw
                return r.MeshQuery(b, !r.blocks.empty() && r.blocks.back().serial);
            }
            if (!draw && op != 0x15 && !query) return;
            const auto copy = draw ? r.CopyRange() : std::pair<u32, u32>{};  // a predicated draw's queries, before it
            // Keep consecutive grab/draw pairs in the dispatch block so they share one read-only depth reduction.
            const bool grab_draw = draw && r.fx_grab.Matches(r.ctx[0x318], r.sh[0x10]);
            if (op == 0x15 || query || r.query_open || linear() || storage_draw() || (draw && r.DlaaResolveDraw(cpu)) || grab_draw) {
                if (r.blocks.empty() || !r.blocks.back().serial) open({si, i}, true);
                if (copy.second) r.CopyQueries(copy);
                r.walk_seg = si, r.walk_pos = i;
                return query ? r.Query(query) : op == 0x15 ? r.Dispatch(b, cpu) : r.Draw(op, b, cpu);
            }
            r.fx_grab.dst = 0;
            while (ci + 1 < r.last_cost.size() && r.last_cost[ci + 1].first <= parallel) ++ci;
            const u64 key = (u64)r.ctx[0x318] << 32 | r.ctx[0x014];
            if (const Impl::Block* cur = r.blocks.empty() ? nullptr : &r.blocks.back();
                !cur || cur->serial || copy.second || (cost >= share && key != pass) || cost >= 2 * share)
                open({si, i}, false), r.blocks.back().first = parallel, r.blocks.back().copy = copy, cost = 0;
            cost += r.last_cost.empty() ? 1.0 : r.last_cost[ci].second;
            pass = key, ++r.blocks.back().draws, ++parallel;
        });
        if (r.query_open) r.Query(8);
        if (!r.blocks.empty() && r.blocks.back().serial) end_serial();
        temp_walked = DiagNow();
        const auto regs = std::make_unique<Impl::Regs>();  // the walk's registers carry over to the next frame
        Impl::SaveRegs(*regs);
        r.next_block = 0;
        Gow3::CpuProbe::BlocksBegin();  // TEMP
        r.Parallel([&](u32 k) { r.RecordBlocks(k); });
        Gow3::CpuProbe::BlocksEnd();
        temp_recorded = DiagNow();
        Impl::LoadRegs(*regs);
        r.last_cost.clear(), r.last_total = 0;
        for (auto& b : r.blocks)
            if (!b.serial && b.draws) r.last_cost.push_back({b.first, b.us / b.draws}), r.last_total += b.us;
        r.cmd = r.primary;
        // As recorded serially: a block continuing the pass the block before left open gets the barrier between draws of
        // one pass, anything else the barrier of a pass end (blocks that recorded nothing pass it on).
        std::vector<VkCommandBuffer> cbs;
        auto execute = [&] { cbs.empty() ? void() : vkCmdExecuteCommands(r.primary, (u32)cbs.size(), cbs.data()), cbs.clear(); };
        const Impl::Block* left_open = nullptr;
        // Lazy pass ends: targets written / sampled since the primary's last full barrier, blocks included; written before a
        // barrier that left the vertex stages out, since the last one that did not.
        std::vector<VkImage> pend_w, pend_r, pend_wv;
        // Mid-frame uploads the blocks left (Resync): once per image and version, before the first block that needs it.
        std::unordered_map<Impl::GuestTex*, u64> uploaded;
        std::vector<Impl::GuestTex*> up;
        std::unordered_set<Impl::GuestTex*> vs_up;  // uploaded ones a vertex shader samples: their upload ends with a full barrier
        std::unordered_set<u64> materialized;       // lazy writes written back (by seq)
        for (auto& b : r.blocks) vs_up.insert(b.resync_vs.begin(), b.resync_vs.end()), b.resync_vs.clear();
        for (auto& b : r.blocks) {
            for (auto [g, need] : b.resync)
                if (u64& have = uploaded[g]; have < need) have = need, up.push_back(g);
            const bool need_lazy = !b.lazy.empty() && std::any_of(b.lazy.begin(), b.lazy.end(), [&](const auto& e) {
                return !materialized.contains(e.first.seq);
            });
            if (!up.empty() || need_lazy) {
                execute(), left_open = nullptr;
                for (VkImage x : pend_w) Impl::Add(pend_wv, x);
                pend_w.clear(), pend_r.clear();
                std::scoped_lock res(r.res_lock);
                const u32 prof_up = r.prof ? r.ProfBegin({.n = (u32)up.size(), .m = (u32)b.lazy.size(), .order = u32(&b - r.blocks.data() + 1) << 16,
                                                         .kind = Gow3::LiveGpuProf::kResync}) : ~0u;
                r.TempLabel(r.primary, "resync");
                Impl::Barrier(r.primary, true);    // the blocks before may still sample them
                for (auto& [w, learn] : b.lazy)
                    if (materialized.insert(w.seq).second) r.Materialize(r.primary, w, learn), pend_wv.clear();
                if (!up.empty()) {
                    const bool frag = std::none_of(up.begin(), up.end(), [&](auto* g) { return vs_up.contains(g); });
                    r.Upload(r.primary, up, nullptr, 0, frag);
                    if (!frag) pend_wv.clear();
                }
                r.ProfEnd(prof_up), r.TempLabelEnd(r.primary);
            }
            if (!b.cb && b.prior_cbs.empty()) continue;
            // What the block did before its first full barrier against what is pending: a full barrier for a written
            // target sampled, the attachment barrier for one written again or overwritten after shader reads.
            // Its vertex shaders sampling a target written before: a barrier for every stage.
            const bool vs = Impl::Overlap(b.vs_in, pend_w) || Impl::Overlap(b.vs_in, pend_wv);
            const bool raw = vs || (b.all && (!pend_w.empty() || !pend_r.empty())) || Impl::Overlap(b.in_r, pend_w);
            const bool war = Impl::Overlap(b.in_w, pend_r);
            if (raw || war || Impl::Overlap(b.in_w, pend_w)) {
                execute();
                if (raw) {
                    const bool frag = !vs;
                    Impl::Barrier(r.primary, frag);
                    if (frag)
                        for (VkImage x : pend_w) Impl::Add(pend_wv, x);
                    else pend_wv.clear();
                    pend_w.clear(), pend_r.clear();
                } else {
                    Impl::PassBarrier(r.primary, !war && left_open && b.clean && b.head == left_open->tail ? VK_DEPENDENCY_BY_REGION_BIT : 0, war);
                    if (war)
                        for (VkImage x : b.in_w) std::erase(pend_r, x);
                }
            }
            if (b.wide) pend_wv.clear();
            else if (b.fenced)
                for (VkImage x : pend_w) Impl::Add(pend_wv, x);
            if (b.fenced) pend_w.clear(), pend_r.clear();
            for (VkImage x : b.out_wv) Impl::Add(pend_wv, x);
            for (VkImage x : b.out_w) Impl::Add(pend_w, x);
            for (VkImage x : b.out_r) Impl::Add(pend_r, x);
            if (b.serial || b.started) left_open = nullptr;
            for (VkCommandBuffer c : b.prior_cbs) cbs.push_back(c);
            if (b.cb) cbs.push_back(b.cb);
            if (b.open) left_open = &b;
        }
        execute();
        Impl::Barrier(r.primary);  // the next frame starts after this one (its prologue fences only its own uploads)
        for (auto& b : r.blocks)
            for (const auto& w : b.writes) r.PushGpuWrite(w);
    }
    const u32 mesh_used = Impl::query_seq;  // the slot's next reset covers them: a replay's registers bring back the old count
    if (saved_regs) Impl::LoadRegs(*saved_regs);
    r.FlushLinearSyncs();
    for (auto& [op, u] : unhandled)  // once per opcode (first frame that has it)
        if (const std::string tag = std::format("PM4 op {:#x} ", op);
            std::none_of(r.stats.notes.begin(), r.stats.notes.end(), [&](const std::string& n) { return n.starts_with(tag); }))
            r.stats.notes.push_back(std::format("{}not executed x{}{}", tag, u.first, u.second));
    // The deferred spans, now that every Track of the frame is done: the blocks its work read, hashed and staged on the
    // recording threads (the copy engine sends them below). The caller may let them change from then on.
    if (!deferred.empty()) {
        static std::vector<u64> map(Impl::kDeferredWords);  // the threads' bitmaps merged (GPU thread)
        {
            std::scoped_lock l(Impl::deferred_lock);
            for (u64* m : Impl::deferred_maps)
                for (u64 k = 0; k < Impl::kDeferredWords; ++k) map[k] |= m[k], m[k] = 0;
        }
        std::vector<WriteRange> ranges;
        for (const Impl::Deferred& s : std::span(r.deferred, r.deferred_n))
            ranges.push_back({s.lo, reinterpret_cast<const void*>(s.lo), s.hi - s.lo, false, true, map.data() + s.word});
        for (auto [lo, hi] : deferred) {
            const auto* s = std::find_if(r.deferred, r.deferred + r.deferred_n, [&](const Impl::Deferred& s) { return s.lo <= lo && hi <= s.hi; });
            if (s == r.deferred + r.deferred_n) {
                ranges.push_back({lo, reinterpret_cast<const void*>(lo), hi - lo, false, true});
                continue;
            }
            u64 read = 0;  // the span's blocks some work read
            for (u64 k = s->word * 64 + ((lo - s->lo) >> 9), end = s->word * 64 + ((hi - s->lo + 511) >> 9), n; k < end; k += n)
                n = std::min(64 - (k & 63), end - k), read += std::popcount(map[k >> 6] >> (k & 63) & (n == 64 ? ~0ull : (1ull << n) - 1));
            RenderProbe::ExcludeArena(lo, hi - std::min(read * Gpu::PieceHash::kMemoryBlock, hi - lo));  // the bytes no work read
        }
        r.deferred_n = 0, r.marked_hi = 0;
        Write(ranges);
        std::fill(map.begin(), map.end(), 0);
    }
    if (staged) staged();
    temp_ts(r.primary, 4);
    const u64 rb_total = r.stats.replay ? 0 : r.RecordReadback(bi);
    const bool rb_async = r.rbq && rb_total;
    if (r.prof) vkCmdWriteTimestamp2(r.primary, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, r.prof_pool, r.prof_base + 2);
    if (r.stats.trace && r.vertex_probe.buf)
        Impl::StageBarrier(r.primary, VK_PIPELINE_STAGE_2_VERTEX_SHADER_BIT, VK_ACCESS_2_SHADER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_HOST_BIT, VK_ACCESS_2_HOST_READ_BIT);
    temp_ts(r.primary, 5), r.TempCheck(r.primary, 7, 0);
    vkEndCommandBuffer(r.primary);
    // What recording staged (the deferred spans, newly tracked pages) goes to VRAM on the copy engine too, before the tables.
    const bool need_xfer = r.use_stage_dev || !r.direct_tables;
    if (need_xfer) {
        vkResetCommandBuffer(r.xfer_cmd, 0);
        vkBeginCommandBuffer(r.xfer_cmd, &bi);
        temp_ts(r.xfer_cmd, 0), r.TempLabel(r.xfer_cmd, "table copy"), r.TempCheck(r.xfer_cmd, 6, 0);
        r.RecordSend(r.xfer_cmd);
    }
    // The mirror upload once the frame in flight is done with the mirror (the game rewrites its arenas while that frame
    // still reads them), then the texture uploads, which read it (their tiling info goes with the tables, on the second queue).
    vkResetCommandBuffer(r.copy_cmd, 0);
    vkBeginCommandBuffer(r.copy_cmd, &bi);
    if (!need_xfer) temp_ts(r.copy_cmd, 0), temp_ts(r.copy_cmd, 1);
    temp_ts(r.copy_cmd, 2), r.TempLabel(r.copy_cmd, "texture uploads");
    GOW3_DIAG r.stats.temp_ms[13] = (double)r.uploads.size();
    r.TempCheck(r.copy_cmd, 4, r.uploads.size());
    if (r.prof)
        vkCmdResetQueryPool(r.copy_cmd, r.prof_pool, r.prof_base, Impl::kProfQueries),
            vkCmdWriteTimestamp2(r.copy_cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, r.prof_pool, r.prof_base);
    const u64 temp_up = r.stats.uploaded;
    if (!r.pending.empty()) {
        Impl::StageBarrier(r.copy_cmd, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT);
        r.Flush(r.copy_cmd);
        Impl::StageBarrier(r.copy_cmd, VK_PIPELINE_STAGE_2_COPY_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT,
                           VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
    } else  // the frame before's readback copies (after its last barrier) still read the mirror this frame writes
        Impl::StageBarrier(r.copy_cmd, VK_PIPELINE_STAGE_2_COPY_BIT, 0, VK_PIPELINE_STAGE_2_COPY_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT, 0);
    GOW3_DIAG r.stats.temp_ms[12] = (r.stats.uploaded - temp_up) / 1048576.0;
    if (!r.prologue_lazy.empty()) {
        for (auto& [w, learn] : r.prologue_lazy)  // earlier writes left in their image that these uploads read
            if (std::erase_if(r.lazy_writes, [&](const Impl::GpuWrite& x) {
                    return x.lo == w.lo && (x.by == w.by || (x.by && w.by && x.by->t.img == w.by->t.img && x.hi <= w.hi));
                }))
                r.Materialize(r.copy_cmd, w, learn);
        r.prologue_lazy.clear();
        r.UpdateLazyBounds();
    }
    for (auto [img, aspect] : r.fresh) {
        Impl::ToGeneral(r.copy_cmd, img, aspect);
        const VkImageSubresourceRange range{aspect, 0, 1, 0, 1};
        const VkClearDepthStencilValue z{1.0f, 0};
        const VkClearColorValue c{};
        if (aspect & VK_IMAGE_ASPECT_DEPTH_BIT) vkCmdClearDepthStencilImage(r.copy_cmd, img, VK_IMAGE_LAYOUT_GENERAL, &z, 1, &range);
        else vkCmdClearColorImage(r.copy_cmd, img, VK_IMAGE_LAYOUT_GENERAL, &c, 1, &range);
    }
    if (!r.display_seeds.empty()) {  // SR display targets made this submission: the flip buffer's last contents, scaled
        Impl::StageBarrier(r.copy_cmd, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT, VK_PIPELINE_STAGE_2_BLIT_BIT,
                           VK_ACCESS_2_TRANSFER_READ_BIT | VK_ACCESS_2_TRANSFER_WRITE_BIT);
        for (const auto& s : r.display_seeds) {
            const VkImageBlit blit{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int)s.gw, (int)s.gh, 1}},
                                   {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {{0, 0, 0}, {(int)s.dw, (int)s.dh, 1}}};
            vkCmdBlitImage(r.copy_cmd, s.guest, VK_IMAGE_LAYOUT_GENERAL, s.disp, VK_IMAGE_LAYOUT_GENERAL, 1, &blit, VK_FILTER_LINEAR);
        }
        Impl::StageBarrier(r.copy_cmd, VK_PIPELINE_STAGE_2_BLIT_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                           VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT);
        r.display_seeds.clear();
    }
    r.Upload(r.copy_cmd, r.uploads, &r.scratch, r.scratch_reserve);
    if (!r.fresh.empty())  // Upload may record nothing (tables full): its closing barrier is no fence for the clears
        Impl::StageBarrier(r.copy_cmd, VK_PIPELINE_STAGE_2_CLEAR_BIT, VK_ACCESS_2_TRANSFER_WRITE_BIT,
                           VK_PIPELINE_STAGE_2_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_2_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_2_ALL_TRANSFER_BIT,
                           VK_ACCESS_2_MEMORY_READ_BIT | VK_ACCESS_2_MEMORY_WRITE_BIT),
            r.fresh.clear();
    if (r.prof) vkCmdWriteTimestamp2(r.copy_cmd, VK_PIPELINE_STAGE_2_ALL_COMMANDS_BIT, r.prof_pool, r.prof_base + 1);
    r.TempLabelEnd(r.copy_cmd), temp_ts(r.copy_cmd, 3);
    vkEndCommandBuffer(r.copy_cmd);
    if (need_xfer) {
        if (!r.direct_tables && r.tables_used) {
            const VkBufferCopy tc{0, 0, std::min(r.tables_used, r.table_bytes)};  // TableAt counts the pieces it refused too
            vkCmdCopyBuffer(r.xfer_cmd, r.tables_host.buf, r.tables.buf, 1, &tc);
        }
        r.TempLabelEnd(r.xfer_cmd), temp_ts(r.xfer_cmd, 1);
        vkEndCommandBuffer(r.xfer_cmd);
    }
    const auto temp_tail = DiagNow();
    if (need_xfer) {
        const VkSubmitInfo xi{VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 0, nullptr, nullptr, 1, &r.xfer_cmd, 1, &r.copied};
        std::scoped_lock lock(*r.xfer_lock);
        temp_call = "xfer submit", r.TempLost("xfer submit", vkQueueSubmit(r.xfer, 1, &xi, VK_NULL_HANDLE)), temp_call = nullptr;
        if (r.temp_lost.load(std::memory_order_relaxed)) { r.Retire(); return; }
    }
    // This frame goes to the GPU before the wait for the frame before (the frame in flight, which records nothing more),
    // so the GPU goes on to it without a gap. The frame's fence: the readback's, which waits for the frame.
    const auto t_recorded = DiagNow();
    r.temp_fence_ms = 0;
    const auto temp_r0 = DiagNow();
    const VkCommandBuffer both[]{r.copy_cmd, r.primary};
    const bool has_binds = !r.pending_binds.empty();
    VkPipelineStageFlags wait_stages[2]{};
    VkSemaphore waits[2]{};
    const u64 wait_vals[2]{0, 0};
    u32 wait_count = 0;
    if (need_xfer) {
        waits[wait_count] = r.copied;
        wait_stages[wait_count++] =
            VK_PIPELINE_STAGE_TRANSFER_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_VERTEX_SHADER_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
    }
    if (has_binds) {
        waits[wait_count] = r.bound_sem;
        wait_stages[wait_count++] = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    }
    const u64 next_tv = r.timeline ? ++r.timeline_value : 0;
    const VkTimelineSemaphoreSubmitInfo tsi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, nullptr, wait_count, wait_count ? wait_vals : nullptr,
                                            1, &next_tv};
    const bool signal_tl_on_main = !rb_async && r.timeline != VK_NULL_HANDLE;
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO, signal_tl_on_main ? &tsi : nullptr, wait_count, waits, wait_stages, 2, both,
                    rb_async ? 1u : (signal_tl_on_main ? 1u : 0u), rb_async ? &r.rendered : &r.timeline};
    {
        std::scoped_lock lock(*r.queue_lock);
        if (has_binds) {
            const VkSparseBufferMemoryBindInfo bi{r.mirror, (u32)r.pending_binds.size(), r.pending_binds.data()};
            VkBindSparseInfo bsi{VK_STRUCTURE_TYPE_BIND_SPARSE_INFO};
            bsi.bufferBindCount = 1, bsi.pBufferBinds = &bi;
            bsi.signalSemaphoreCount = 1, bsi.pSignalSemaphores = &r.bound_sem;
            Impl::Stalled(r.stall_binds, r.stall_bind_ns, [&] {
                temp_call = "bind sparse", r.TempLost("bind sparse", vkQueueBindSparse(r.queue, 1, &bsi, VK_NULL_HANDLE)), temp_call = nullptr;  // TEMP fault
            });
            r.pending_binds.clear();
            if (r.temp_lost.load(std::memory_order_relaxed)) { r.Retire(); return; }
        }
        const VkFence done = rb_async ? VK_NULL_HANDLE : r.fence;
        temp_call = "submit";
        const VkResult result = r.presentation ? r.presentation->Submit(r.queue, si, done) : vkQueueSubmit(r.queue, 1, &si, done);
        r.TempLost("submit", result);
        temp_call = nullptr;
        if (r.dlaa.rotating_scene) {
            if (result == VK_SUCCESS) r.CommitDlaaOutput();
            else r.dlaa.rotating_scene = nullptr;
        }
        if (r.temp_lost.load(std::memory_order_relaxed)) { r.Retire(); return; }
    }
    if (rb_async) {
        const VkPipelineStageFlags rb_wait_stage = VK_PIPELINE_STAGE_TRANSFER_BIT;
        const u64 rb_wait_val = 0;
        const VkTimelineSemaphoreSubmitInfo rtsi{VK_STRUCTURE_TYPE_TIMELINE_SEMAPHORE_SUBMIT_INFO, nullptr, 1, &rb_wait_val, 1, &next_tv};
        const VkSubmitInfo ri{VK_STRUCTURE_TYPE_SUBMIT_INFO, r.timeline ? &rtsi : nullptr, 1, &r.rendered, &rb_wait_stage, 1, &r.rb_cmd,
                              r.timeline ? 1u : 0u, &r.timeline};
        std::scoped_lock lock(r.rbq_lock);
        temp_call = "readback submit", r.TempLost("readback submit", vkQueueSubmit(r.rbq, 1, &ri, r.fence)), temp_call = nullptr;
        if (r.temp_lost.load(std::memory_order_relaxed)) { r.Retire(); return; }
    }
    const auto temp_submitted = DiagNow();
    r.Retire();
    r.Reap();
    const auto t_retired = DiagNow();
    auto ms = [](auto a, auto b) { return std::chrono::duration<double, std::milli>(b - a).count(); };
    const double retire_ms = ms(t_recorded, temp_r0) + ms(temp_submitted, t_retired);
    GOW3_DIAG {
        if (temp_walked.time_since_epoch().count()) {
            const double phases[8]{ms(t_begin, temp_setup), ms(temp_setup, temp_walked), ms(temp_walked, temp_recorded), ms(temp_recorded, temp_tail),
                                   ms(temp_tail, t_recorded), r.temp_fence_ms, retire_ms - r.temp_fence_ms, ms(temp_r0, temp_submitted)};
            std::copy_n(phases, 8, r.stats.temp_ms);
        }
        r.stats.temp_barriers[0] = Impl::temp_bars[0], r.stats.temp_barriers[1] = Impl::temp_bars[1];
    }
    if (Impl::temp_barsites && r.frame % 60 == 0) {
        std::scoped_lock l(Impl::temp_site_lock);
        for (auto [line, n] : Impl::temp_sites) std::fprintf(stderr, "BARSITE line %u: %.1f/frame\n", line, n / 60.0);
        Impl::temp_sites.clear();
    }
    r.boom_used[r.slot] = std::min(r.boom_next.exchange(0, std::memory_order_relaxed), Impl::kBoomDraws);
    if (Impl::boom_on) {  // this frame's reads, skipped ranges and torn snapshots (its recording threads are done), for FrameDump
        std::scoped_lock lock(r.tear_lock, Impl::read_lock);
        r.stats.frame = r.frame;
        for (auto* v : Impl::read_lists) r.stats.reads.insert(r.stats.reads.end(), v->begin(), v->end()), v->clear();
        for (auto* v : Impl::gpu_read_lists) r.stats.gpu_reads.insert(r.stats.gpu_reads.end(), v->begin(), v->end()), v->clear();  // TEMP coverage
        r.stats.tears.insert(r.stats.tears.end(), r.tears.begin(), r.tears.end()), r.tears.clear();
        r.stats.skips.insert(r.stats.skips.end(), r.skips.begin(), r.skips.end()), r.skips.clear();
    }
    constexpr auto relaxed = std::memory_order_relaxed;
    r.stats.compiles = r.stall_compiles.exchange(0, relaxed), r.stats.compile_waits = r.stall_waits.exchange(0, relaxed);
    r.stats.binds = r.stall_binds.exchange(0, relaxed), r.stats.evicts = r.stall_evicts.exchange(0, relaxed);
    r.stats.compile_wait_ms = float(r.stall_wait_ns.exchange(0, relaxed) * 1e-6), r.stats.bind_ms = float(r.stall_bind_ns.exchange(0, relaxed) * 1e-6);
    r.stats.evict_ms = float(r.stall_evict_ns.exchange(0, relaxed) * 1e-6);
    r.stats.reaped = r.reaped.exchange(0, relaxed), r.stats.reap_max_ms = float(r.reap_max_ns.exchange(0, relaxed) * 1e-6);
    {
        std::scoped_lock lock(r.compiled_lock);
        r.stats.compiled.clear(), r.stats.compiled.swap(r.compiled);
    }
    r.NoteFrameBuffers();
    r.slot_rays[r.slot] = (u32)r.query_blocks.size(), r.slot_mesh[r.slot] = mesh_used;
    r.SwapFrame();
    {
        std::scoped_lock lk(r.flight_publish_lock);
        r.flight.busy = true, r.flight.published = false, r.flight.replay = r.stats.replay;
        r.flight.queries = (u32)r.query_blocks.size(), r.flight.frame = r.frame;
        r.flight.timeline_val = (r.timeline && next_tv) ? next_tv : 0;
        r.flight.query_blocks.swap(r.query_blocks);
        r.flight.on_retired = {};
    }
    r.pending_elements.insert(r.pending_elements.end(), r.recorded_elements.begin(), r.recorded_elements.end()), r.recorded_elements.clear();
    r.stage_at = 0, r.stage_used = 0;  // the retired frame's staging chunks
    r.TrimFrameBuffers();
    GOW3_DIAG r.stats.record_ms = ms(t_begin, t_recorded), r.stats.gpu_ms = retire_ms;
    if (r.stats.trace) r.Retire();  // probes below, and the dump reads the targets
    if (r.flight.busy && r.timeline && next_tv) {
        {
            std::scoped_lock lk(r.retire_lock);
            r.retire_target = next_tv;
        }
        r.retire_cv.notify_one();
    }
    if (!r.probes.empty() || !r.index_probes.empty()) r.CollectTraceProbes();
    GOW3_DIAG {
        std::scoped_lock lock(r.note_lock);
        r.stats.report.insert(r.stats.report.end(), std::make_move_iterator(r.report.begin()), std::make_move_iterator(r.report.end()));
        r.report.clear();
    }
}

// ---- Diagnostics: exploded-vertex capture & traced probes ----

// Debug (boom_on), per draw, on the vertex stage's user data: (a) each 64-bit pointer whose 16 bytes differ between the frame's staged
// snapshot and guest memory now (the game wrote after the snapshot); (b) each V# of 0x40-byte records (a bone palette: three rows and
// a translation of 3 floats every 16 bytes): the records that are not finite, have a row far from unit length or a huge translation,
// and, with two such V#s (the velocity pass reads this and the previous frame's palette), the records whose translations are far
// apart. Logged when a program's counts change and once per frame while it has offenders, with the first offender.
void Renderer::Impl::BoomUser(const u32* user, const CpuRead& cpu) {
    struct Last {
        u32 bad[2]{}, apart = 0;
        u64 frame = 0;
    };
    static std::mutex lock;
    static std::map<std::pair<u64, u32>, Last> last;
    static std::atomic<u32> late_logged{0};
    for (u32 i = 0; i < 16; i += 2) {
        const u64 p = user[i] | (u64)user[i + 1] << 32;
        if (p < 0x10000 || (p & 3)) continue;
        const u32* now = static_cast<const u32*>(cpu(p, 16));
        if (!now) continue;
        const auto at = std::upper_bound(boom_snap.begin(), boom_snap.end(), p, [](u64 a, const BoomSnap& s) { return a < s.lo; });
        if (at == boom_snap.begin() || p + 16 > std::prev(at)->hi) continue;
        const u32* staged = reinterpret_cast<const u32*>(std::prev(at)->p + (p - std::prev(at)->lo));
        if (std::memcmp(staged, now, 16) && late_logged.fetch_add(1) < 64)
            Note(std::format("BOOM user: frame {} vs {:x} s{}:s{} -> {:x} WRITTEN AFTER THE SNAPSHOT: now {:08x} {:08x} {:08x} {:08x} staged {:08x} {:08x} {:08x} {:08x}", frame,
                             read_prog, i, i + 1, p, now[0], now[1], now[2], now[3], staged[0], staged[1], staged[2], staged[3]));
    }
    const float* pal[2]{};
    u32 count[2]{}, bad[2]{}, first_bad[2]{~0u, ~0u}, regs[2]{}, n_pal = 0;
    u64 bases[2]{};
    for (u32 g = 4; g < 16 && n_pal < 2; g += 4) {
        const u32 stride = user[g + 1] >> 16 & 0x3FFF, n = std::min(user[g + 2], 512u);
        if (stride != 0x40 || n < 2) continue;
        const u64 base = user[g] | (u64)(user[g + 1] & 0xFFFF) << 32;
        const float* m = static_cast<const float*>(cpu(base, n * 0x40ull));
        if (!m) continue;
        const u32 k = n_pal++;
        pal[k] = m, count[k] = n, regs[k] = g, bases[k] = base;
        for (u32 r = 0; r < n; ++r) {
            const float* f = m + r * 16;
            bool ok = true;
            for (u32 row = 0; row < 3; ++row) {
                const float len2 = f[row * 4] * f[row * 4] + f[row * 4 + 1] * f[row * 4 + 1] + f[row * 4 + 2] * f[row * 4 + 2];
                ok &= len2 > 1e-4f && len2 < 1e4f;  // a row of a bone matrix is not near zero (scaled bones are 0.08 long); NaN fails both
            }
            ok &= std::fabs(f[12]) < 1e5f && std::fabs(f[13]) < 1e5f && std::fabs(f[14]) < 1e5f;
            if (!ok && !bad[k]++) first_bad[k] = r;
        }
    }
    if (!n_pal) return;
    u32 apart = 0, first_apart = ~0u;
    float apart_d = 0;
    if (n_pal == 2)
        for (u32 r = 0; r < std::min(count[0], count[1]); ++r) {
            const float* a = pal[0] + r * 16 + 12;
            const float* b = pal[1] + r * 16 + 12;
            const float d = std::fabs(a[0] - b[0]) + std::fabs(a[1] - b[1]) + std::fabs(a[2] - b[2]);
            if (!(d < 50.f) && !apart++) first_apart = r, apart_d = d;
        }
    bool log;
    {
        std::scoped_lock l(lock);
        Last& e = last[{read_prog, user[4]}];
        log = e.bad[0] != bad[0] || e.bad[1] != bad[1] || e.apart != apart || ((bad[0] || bad[1] || apart) && e.frame != frame);  // changes, and each frame with offenders
        e.bad[0] = bad[0], e.bad[1] = bad[1], e.apart = apart, e.frame = frame;
    }
    if (!log) return;
    std::string s = std::format("BOOM bones: frame {} vs {:x}: {} palettes", frame, read_prog, n_pal);
    for (u32 k = 0; k < n_pal; ++k) {
        s += std::format("; s{} V# {:x} x{}: {} bad", regs[k], bases[k], count[k], bad[k]);
        if (bad[k]) {
            const float* f = pal[k] + first_bad[k] * 16;
            s += std::format(" (first #{}:", first_bad[k]);
            for (u32 q = 0; q < 16; ++q) s += std::format(" {:g}", f[q]);
            s += ")";
        }
    }
    if (apart) s += std::format("; {} records far apart between the palettes, first #{} by {:g}", apart, first_apart, apart_d);
    Note(s);
}

void Renderer::Impl::BeginTraceProbes() {
    Retire();
    for (auto& b : probe_old_bufs) FreeBuffer(b);
    probe_old_bufs.clear();
    for (auto& img : probe_old_imgs) FreeImage(img);
    probe_old_imgs.clear();
    if (!q_stat) {
        VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO, nullptr, 0, VK_QUERY_TYPE_PIPELINE_STATISTICS, kProbes, kStats};
        vkCreateQueryPool(dev, &qi, nullptr, &q_stat);
        qi.queryType = VK_QUERY_TYPE_OCCLUSION, qi.pipelineStatistics = 0;
        vkCreateQueryPool(dev, &qi, nullptr, &q_occ);
        probe_buf = MakeBuffer(kProbes * kProbeBytes, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
        VkPhysicalDeviceFeatures features{};
        vkGetPhysicalDeviceFeatures(pd, &features);
        if (features.vertexPipelineStoresAndAtomics)
            vertex_probe = MakeBuffer(kProbes * kVertexProbe, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
        // TEMP index probe: the record's address comes in the first two push constant dwords (VS user data in a guest program).
        index_probe = MakeBuffer(kProbes * kIndexProbe, VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, true);
        std::string err;
        const auto spirv = compiler.Spirv(R"(#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require
layout(buffer_reference, scalar) buffer Rec { uint n, lo, hi; };
layout(push_constant, scalar) uniform Push { Rec rec; };
void main() {
    atomicAdd(rec.n, 1u);
    atomicMin(rec.lo, uint(gl_VertexIndex));
    atomicMax(rec.hi, uint(gl_VertexIndex));
    gl_Position = vec4(0.0, 0.0, 0.0, 1.0);
}
)", shaderc_vertex_shader, err);
        if (caps.path == ShaderPath::Objects) {
            index_probe_vs = spirv.empty() ? VK_NULL_HANDLE : Create(spirv, VK_SHADER_STAGE_VERTEX_BIT, VK_SHADER_STAGE_FRAGMENT_BIT);
            if (!index_probe_vs) Report("Index probe: no vertex shader " + err.substr(0, 300));
        } else {
            index_probe_mod = spirv.empty() ? VK_NULL_HANDLE : CreateShaderModule(spirv);
            if (!index_probe_mod) Report("Index probe: no vertex shader module " + err.substr(0, 300));
        }
    }
    if (index_probe.ptr)
        for (u32* p = (u32*)index_probe.ptr, *end = p + kProbes * kIndexProbe / 4; p < end; p += 3) p[0] = 0, p[1] = ~0u, p[2] = 0;
    probes.clear(), stat_count = 0, index_probes.clear(), traced_tex.clear();
    if (vertex_probe.ptr) std::memset(vertex_probe.ptr, 0, kProbes * kVertexProbe);
    vkResetQueryPool(dev, q_stat, 0, kProbes), vkResetQueryPool(dev, q_occ, 0, kProbes);
}

void Renderer::Impl::EnsureProbeHash() {
    if (probe_hash_cs || probe_hash_pl) return;
    std::string err;
    const auto spirv = compiler.Spirv(R"(#version 460
#extension GL_EXT_buffer_reference : require
#extension GL_EXT_scalar_block_layout : require
layout(local_size_x = 256) in;
layout(buffer_reference, scalar) readonly buffer Src { uint w[]; };
layout(buffer_reference, scalar) buffer Dst { uint h[]; };
layout(push_constant, scalar) uniform PC { Src src; Dst dst; uint bytes; };
void main() {
    uint i = gl_GlobalInvocationID.x;
    uint nwords = (bytes + 3u) >> 2u;
    if (i >= nwords) return;
    uint v = src.w[i];
    if (i + 1u == nwords && (bytes & 3u) != 0u) v &= (1u << ((bytes & 3u) * 8u)) - 1u;
    uint m = (v ^ (i * 0x9e3779b1u + 0x85ebca6bu)) * 0x85ebca6bu;
    m ^= m >> 13u;
    m *= 0xc2b2ae35u;
    atomicXor(dst.h[0], m);
    atomicAdd(dst.h[1], m ^ (v * 0x27d4eb2du));
    if (i == 0u) dst.h[2] = v;
}
)", shaderc_compute_shader, err);
    if (spirv.empty()) return Report("Probe hash shader: " + err.substr(0, 300));
    if (caps.path == ShaderPath::Objects) probe_hash_cs = Create(spirv, VK_SHADER_STAGE_COMPUTE_BIT, 0);
    else probe_hash_pl = CreateComputePipeline(spirv);
}

// After a traced draw/dispatch: one texel of `t` (multisampled targets resolved) into the probe buffer: the scissor centre,
// GOW3_PROBE_XY=<x>:<y> (16x16), or stats.probe_rect (<=16x16 direct or GPU-hashed arbitrary rect) for draws that touch it.
void Renderer::Impl::ProbeColor(const Target* t, const VkRect2D& sc, u32 stat_idx, bool px) {
    const u64 at_buf = probes.size() * kProbeBytes;
    probes.push_back({stats.trace_lines.size() - 1, t && sc.extent.width && sc.extent.height ? std::min(16u, TexelBytes(t->fmt)) : 0, 0, px, stat_idx});
    if (!probes.back().bytes || !probe_buf.buf) return;
    EndRendering();
    if (stat_idx == ~0u) Barrier(cmd);
    auto resolve_copy = [&](std::map<VkFormat, Tex>& cache, VkExtent2D alloc_ext, VkOffset3D at, VkExtent3D ext, VkBuffer dst_buf, u64 dst_off) -> bool {
        VkImage src = t->t.img;
        VkOffset3D from = at;
        if (t->samples > 1) {
            Tex& one = cache[t->fmt];
            if (!one.img) {
                one = MakeImage(VK_IMAGE_TYPE_2D, VK_IMAGE_VIEW_TYPE_2D, t->fmt, alloc_ext.width, alloc_ext.height, 1, 1, VK_SAMPLE_COUNT_1_BIT,
                                VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT, VK_IMAGE_ASPECT_COLOR_BIT, 1, 0, true);
                if (!one.img) return false;
                ToGeneral(cmd, one.img, VK_IMAGE_ASPECT_COLOR_BIT);
            }
            const VkImageResolve rs{{VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, at, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, {}, ext};
            vkCmdResolveImage(cmd, t->t.img, VK_IMAGE_LAYOUT_GENERAL, one.img, VK_IMAGE_LAYOUT_GENERAL, 1, &rs);
            Barrier(cmd);
            src = one.img, from = {};
        }
        const VkBufferImageCopy bc{dst_off, 0, 0, {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1}, from, ext};
        vkCmdCopyImageToBuffer(cmd, src, VK_IMAGE_LAYOUT_GENERAL, dst_buf, 1, &bc);
        return true;
    };
    if (stats.probe_rect_enable) {
        const int rx0 = std::clamp(int(stats.probe_rect[0] * float(t->w)), 0, int(t->w) - 1);
        const int ry0 = std::clamp(int(stats.probe_rect[1] * float(t->h)), 0, int(t->h) - 1);
        const u32 rw = std::clamp(u32(std::ceil(stats.probe_rect[2] * float(t->w))), 1u, t->w - u32(rx0));
        const u32 rh = std::clamp(u32(std::ceil(stats.probe_rect[3] * float(t->h))), 1u, t->h - u32(ry0));
        if (sc.offset.x + int(sc.extent.width) <= rx0 || rx0 + int(rw) <= sc.offset.x ||
            sc.offset.y + int(sc.extent.height) <= ry0 || ry0 + int(rh) <= sc.offset.y) {
            probes.back().bytes = 0;
            return;
        }
        if (rw <= 16 && rh <= 16) {
            probes.back().rect = rw * rh * probes.back().bytes;
            if (!resolve_copy(probe_img, {16, 16}, {rx0, ry0, 0}, {rw, rh, 1}, probe_buf.buf, at_buf)) {
                probes.back().bytes = 0, probes.back().rect = 0;
                return;
            }
            Barrier(cmd);
            return;
        }
        EnsureProbeHash();
        if (!probe_hash_cs && !probe_hash_pl) {
            probes.back().bytes = 0;
            return;
        }
        const u64 need = u64(rw) * rh * 16;
        if (probe_scratch.size < need) {
            if (probe_scratch.buf) probe_old_bufs.push_back(probe_scratch);
            probe_scratch = MakeBuffer(need, VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_STORAGE_BUFFER_BIT, false, "probe_scratch");
            if (!probe_scratch.buf) {
                probes.back().bytes = 0;
                return;
            }
        }
        if (t->samples > 1 && (rw > probe_resolve_ext.width || rh > probe_resolve_ext.height)) {
            for (auto& [f, img] : probe_resolve) probe_old_imgs.push_back(img);
            probe_resolve.clear();
            probe_resolve_ext = {std::max(rw, probe_resolve_ext.width), std::max(rh, probe_resolve_ext.height)};
        }
        if (!resolve_copy(probe_resolve, probe_resolve_ext, {rx0, ry0, 0}, {rw, rh, 1}, probe_scratch.buf, 0)) {
            probes.back().bytes = 0;
            return;
        }
        vkCmdFillBuffer(cmd, probe_buf.buf, at_buf, 16, 0);
        Barrier(cmd);
        if (caps.path == ShaderPath::Objects) {
            const VkShaderStageFlagBits stage = VK_SHADER_STAGE_COMPUTE_BIT;
            BindShaders(cmd, 1, &stage, &probe_hash_cs);
        } else {
            vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_COMPUTE, probe_hash_pl);
        }
        struct { u64 src, dst; u32 bytes; } pc{probe_scratch.addr, probe_buf.addr + at_buf, rw * rh * probes.back().bytes};
        vkCmdPushConstants(cmd, layout, VK_SHADER_STAGE_ALL, 0, sizeof(pc), &pc);
        dyn.pushed = false;
        vkCmdDispatch(cmd, (((pc.bytes + 3u) >> 2) + 255u) / 256u, 1, 1);
        Barrier(cmd);
        probes.back().rect = ~0u;
        return;
    }
    static const float* xy = [] {
        static float f[2];
        char* y;
        const char* e = DebugOption("GOW3_PROBE_XY");
        if (!e) return (float*)nullptr;
        f[0] = std::clamp(std::strtof(e, &y), 0.0f, 1.0f), f[1] = std::clamp(*y ? std::strtof(y + 1, nullptr) : 0.5f, 0.0f, 1.0f);
        return f;
    }();
    const VkOffset3D at = xy ? VkOffset3D{std::min(int(xy[0] * t->w), (int)t->w - 1), std::min(int(xy[1] * t->h), (int)t->h - 1), 0}
                             : VkOffset3D{sc.offset.x + (int)sc.extent.width / 2, sc.offset.y + (int)sc.extent.height / 2, 0};
    const VkExtent3D ext = xy ? VkExtent3D{std::min(16u, t->w - at.x), std::min(16u, t->h - at.y), 1} : VkExtent3D{1, 1, 1};
    if (xy) probes.back().rect = ext.width * ext.height * probes.back().bytes;
    if (!resolve_copy(probe_img, {16, 16}, at, ext, probe_buf.buf, at_buf)) return;
    Barrier(cmd);
}

void Renderer::Impl::CollectTraceProbes() {
    if (!probes.empty()) {
        // prims, VS invocations, clipping in/out, FS invocations; samples passing depth/stencil; texel (hex, high byte first).
        // The frame has retired: no wait (a draw inside an occlusion query of the frame never began its own).
        std::vector<u64> st((size_t)stat_count * 5), occ(stat_count);
        if (stat_count) {
            vkGetQueryPoolResults(dev, q_stat, 0, stat_count, st.size() * 8, st.data(), 40, VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WAIT_BIT);
            vkGetQueryPoolResults(dev, q_occ, 0, stat_count, occ.size() * 8, occ.data(), 8, VK_QUERY_RESULT_64_BIT);
        }
        for (u32 i = 0; i < (u32)probes.size(); ++i) {
            const Probe& p = probes[i];
            std::string& l = stats.trace_lines[p.line];
            if (p.stat_idx != ~0u) {
                const u64* s = &st[(size_t)p.stat_idx * 5];
                l += std::format(" || prims {} vs {} clip {}/{} fs {} px {}", s[0], s[1], s[2], s[3], s[4], p.px ? std::to_string(occ[p.stat_idx]) : "-");
            } else {
                l += " || dispatch";
            }
            if (probe_buf.ptr) {
                const u8* texels = probe_buf.ptr + (size_t)i * kProbeBytes;
                if (p.rect == ~0u) {
                    if (p.bytes) {
                        const u32* h = (const u32*)texels;
                        l += std::format(" c {:08x} h {:08x}{:08x}", h[2], h[0], h[1]);
                    }
                } else {
                    if (p.bytes) l += " c ";
                    for (u32 k = p.bytes; k--;) l += std::format("{:02x}", texels[k]);
                    if (p.rect) l += std::format(" h {:08x}", (u32)::Gpu::PieceHash::DebugHash(texels, p.rect));
                }
            }
            if (!vertex_probe.ptr || p.stat_idx == ~0u) continue;
            const auto& vertex = reinterpret_cast<const Gcn::VertexProbeRecord*>(vertex_probe.ptr)[p.stat_idx];
            if (vertex.taken) {
                const auto& pos = vertex.position;
                l += std::format(" pos {:g} {:g} {:g} {:g} @{}", pos[0], pos[1], pos[2], pos[3], vertex.index);
            }
            if (vertex.bad_count) {
                const auto& pos = vertex.bad_position;
                l += std::format(" BOOM {} @{} ({:g} {:g} {:g} {:g})", vertex.bad_count, vertex.bad_index, pos[0], pos[1], pos[2], pos[3]);
            }
            if (static const char* want = DebugOption("GOW3_PROBE_DRAW"); vertex.taken && want && std::strtoull(want, nullptr, 10) == p.line)
                for (u32 k = 0; k < 64; ++k) {
                    const u32 bits = vertex.registers[k];
                    l += std::format("{}v{}={:x}/{:g}", k % 8 ? " " : "\n  ", k, bits, std::bit_cast<float>(bits));
                }
        }
        probes.clear();  // read once: the dump takes the lines after this Submit
        stat_count = 0;
    }
    if (!index_probes.empty()) {  // TEMP index probe: per way {invocations, lowest, highest}; a way that differs from the CPU's range is marked
        if (!index_probe.ptr) {
            index_probes.clear();
            return;
        }
        static constexpr const char* kWay[]{"window", "exact", "sized"};
        u32 readable = 0, match[3]{}, none[3]{};
        for (size_t i = 0; i < index_probes.size(); ++i) {
            const IndexProbe& p = index_probes[i];
            const u32* g = (const u32*)(index_probe.ptr + i * kIndexProbe);
            std::string& l = stats.trace_lines[p.line];
            l += " || gpu index";
            readable += p.lo <= p.hi;
            for (u32 w = 0; w < (BindIndex2 ? 3u : 2u); ++w, g += 3) {
                const bool same = g[0] && g[1] == p.lo && g[2] == p.hi;
                match[w] += same && p.lo <= p.hi, none[w] += !g[0];
                l += g[0] ? std::format(" {} {}x [{}, {}]{}", kWay[w], g[0], g[1], g[2], same || p.lo > p.hi ? "" : " DIFFERS") : std::format(" {} none", kWay[w]);
            }
        }
        std::string s;
        for (u32 w = 0; w < (BindIndex2 ? 3u : 2u); ++w) s += std::format("; {} binding equals the CPU's range in {}, ran no vertex in {}", kWay[w], match[w], none[w]);
        Report(std::format("Index probe: frame {}, {} indexed draws, {} with readable indices{}", frame, index_probes.size(), readable, s));
        index_probes.clear();
    }
}
} // namespace Gpu
