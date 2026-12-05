// SPDX-License-Identifier: GPL-2.0-or-later
#include "debug/live_frame.h"
#include "debug/debug.h"
#include "gpu/vk_gpu.h"
#include "main/host.h"
#include "present/hdr.h"
#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_IMAGE_WRITE_STATIC
#include "externals/stb/stb_image_write.h"

namespace Gow3::LiveFrame {
namespace {
enum RequestFlags : u32 {
    kWantDraws = 1u << 0,
    kWantTargets = 1u << 1,
    kWantTextures = 1u << 2,
    kWantSpirv = 1u << 3,
    kWantScreen = 1u << 4,
    kWantProbe = 1u << 5,
    kOpCapture = 1u << 8,
    kOpFreeze = 1u << 9,
    kOpThaw = 1u << 10,
    kOpStep = 1u << 11,
};

enum StateBits : u32 {
    kStateHeld = 1u << 0,
    kStateCaptureBusy = 1u << 1,
    kStateScreenBusy = 1u << 2,
};

struct Request {
    u32 flags;
    u32 step_count;
    u32 freeze_timeout_ms;
    u32 step_dt_us;  // step: each released frame's step in us (0: the last running one)
    u64 stop_draw;
    float probe_rect[4];
    u64 target_filter;
    char out_dir[512];
};
static_assert(sizeof(Request) == 560);
static_assert(offsetof(Request, stop_draw) == 16);
static_assert(offsetof(Request, probe_rect) == 24);
static_assert(offsetof(Request, target_filter) == 40);
static_assert(offsetof(Request, out_dir) == 48);

struct Info {
    u32 version = 1;
    u32 request_size = sizeof(Request);
    Request* req{};
    char* error_msg{};
    std::atomic<u64> seq{0};
    std::atomic<u64> held_frame{0};
    std::atomic<u32> state{0};
    std::atomic<u32> last_error{0};
    std::atomic<u32> draws_count{0};
    std::atomic<u32> targets_count{0};
    std::atomic<u32> textures_count{0};
    std::atomic<u32> screen_format{0};
    std::atomic<u32> screen_w{0};
    std::atomic<u32> screen_h{0};
    std::atomic<s32> area_x{0};
    std::atomic<s32> area_y{0};
    std::atomic<u32> area_w{0};
    std::atomic<u32> area_h{0};
};
static_assert(offsetof(Info, req) == 8);
static_assert(offsetof(Info, error_msg) == 16);
static_assert(offsetof(Info, seq) == 24);
static_assert(offsetof(Info, held_frame) == 32);
static_assert(offsetof(Info, state) == 40);
static_assert(offsetof(Info, last_error) == 44);
static_assert(offsetof(Info, draws_count) == 48);
static_assert(offsetof(Info, targets_count) == 52);
static_assert(offsetof(Info, textures_count) == 56);
static_assert(offsetof(Info, screen_format) == 60);
static_assert(offsetof(Info, screen_w) == 64);
static_assert(offsetof(Info, screen_h) == 68);
static_assert(offsetof(Info, area_x) == 72);
static_assert(offsetof(Info, area_y) == 76);
static_assert(offsetof(Info, area_w) == 80);
static_assert(offsetof(Info, area_h) == 84);

Request request{};
char error_buf[256]{};
Info info{.req = &request, .error_msg = error_buf};

std::mutex mtx;
std::condition_variable cv;
std::mutex png_mtx;

bool want_freeze = false;
std::atomic<bool> half_screen{false};  // the next screen.png at half size (automatic collection keeps the report small)
bool held = false;
bool shutting_down = false;
u32 steps_left = 0;
u32 step_dt_us = 0;
std::atomic<s32> resume_us{-1};  // the next frame's step after a hold or a step: -1 none, 0 the last running one
std::atomic<u32> auto_freeze_ms{0};
std::chrono::steady_clock::time_point freeze_until{};

bool capture_pending = false;
bool capture_running = false;
bool screen_pending = false;
bool screen_running = false;
Request active_req{};
std::string screen_dir;

void SetActiveBit(u32 bit, bool on) {
    u32 cur = active.load(std::memory_order_relaxed);
    while (!active.compare_exchange_weak(cur, on ? (cur | bit) : (cur & ~bit), std::memory_order_release, std::memory_order_relaxed)) {}
}

void UpdateStateLocked() {
    const u32 s = (held ? kStateHeld : 0u) |
                  ((capture_pending || capture_running) ? kStateCaptureBusy : 0u) |
                  ((screen_pending || screen_running) ? kStateScreenBusy : 0u);
    info.state.store(s, std::memory_order_release);
}

void SetErrorLocked(u32 code, std::string_view msg) {
    info.last_error.store(code, std::memory_order_release);
    std::memset(error_buf, 0, sizeof(error_buf));
    if (!msg.empty()) std::memcpy(error_buf, msg.data(), std::min(msg.size(), sizeof(error_buf) - 1));
}

void WritePngToVector(void* ctx, void* data, int size) {
    auto* out = static_cast<std::vector<u8>*>(ctx);
    const auto* bytes = static_cast<const u8*>(data);
    out->insert(out->end(), bytes, bytes + size);
}

bool WriteBytes(const std::filesystem::path& path, const void* data, size_t size) {
    std::ofstream f(path, std::ios::binary | std::ios::trunc);
    if (!f) return false;
    f.write(static_cast<const char*>(data), std::streamsize(size));
    return bool(f);
}

bool WritePng(const std::filesystem::path& path, u32 w, u32 h, const u8* rgba) {
    if (!w || !h || !rgba) return false;
    std::vector<u8> png;
    {
        std::scoped_lock lock(png_mtx);
        stbi_write_png_compression_level = 2;
        stbi_write_png_to_func(WritePngToVector, &png, int(w), int(h), 4, rgba, int(w * 4));
    }
    return !png.empty() && WriteBytes(path, png.data(), png.size());
}

float HalfToFloat(u16 h) {
    const u32 e = (h >> 10) & 0x1Fu, m = h & 0x3FFu;
    return (h >> 15 ? -1.0f : 1.0f) * (e ? std::ldexp(1.0f + float(m) / 1024.0f, int(e) - 15) : std::ldexp(float(m) / 1024.0f, -14));
}

u8 FloatTo8(float v) {
    return u8(std::clamp(std::isnan(v) ? 0.0f : v * 255.0f + 0.5f, 0.0f, 255.0f));
}
} // namespace

void Begin(Gpu::Stats& stats) {
    Request cur{};
    {
        std::scoped_lock lock(mtx);
        if (!capture_pending || capture_running) return;
        cur = active_req;
        capture_pending = false;
        capture_running = true;
        SetActiveBit(kCapture, false);
        UpdateStateLocked();
    }
    stats.trace = true;
    stats.stop = cur.stop_draw;
    stats.trace_spirv_enable = (cur.flags & kWantSpirv) != 0;
    stats.probe_rect_enable = (cur.flags & kWantProbe) != 0;
    if (stats.probe_rect_enable) std::copy_n(cur.probe_rect, 4, stats.probe_rect);
}

void End(Gpu::Renderer& r, Gpu::Stats& stats) {
    Request cur{};
    {
        std::scoped_lock lock(mtx);
        if (!capture_running) return;
        cur = active_req;
    }

    const std::filesystem::path dir(std::string_view(cur.out_dir, strnlen(cur.out_dir, sizeof(cur.out_dir))));
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    u32 err_code = ec ? 3u : 0u;
    std::string err_text = ec ? std::format("failed to create output dir: {}", ec.message()) : std::string{};

    u32 draws_written = 0, targets_written = 0, textures_written = 0;

    if (!err_code && (cur.flags & (kWantDraws | kWantProbe))) {
        std::string report;
        report.reserve(stats.trace_lines.size() * 192);
        for (size_t i = 0; i < stats.trace_lines.size(); ++i) report += std::format("draw {} {}\n", i, stats.trace_lines[i]);
        if (!WriteBytes(dir / "draws.txt", report.data(), report.size())) {
            err_code = 4, err_text = "failed to write draws.txt";
        } else {
            draws_written = u32(stats.trace_lines.size());
        }
    }

    if (!err_code && (cur.flags & kWantSpirv) && !stats.trace_spirv.empty()) {
        std::filesystem::create_directories(dir / "spirv", ec);
        for (const auto& [prog, spirv] : stats.trace_spirv)
            WriteBytes(dir / "spirv" / std::format("{}.spv", prog), spirv.data(), spirv.size());
    }

    if (!err_code && (cur.flags & kWantTargets)) {
        const auto targets = r.ReadTargets();
        for (const auto& t : targets) {
            if (cur.target_filter && t.base != cur.target_filter) continue;
            if (t.rgba.empty()) continue;
            const auto path = dir / std::format("{}-{:x}-{}x{}-f{}.png", t.depth ? "z" : "rt", t.base, t.w, t.h, t.format);
            if (WritePng(path, t.w, t.h, t.rgba.data())) ++targets_written;
        }
    }

    if (!err_code && (cur.flags & kWantTextures)) {
        const auto textures = r.ReadTextures(true);
        std::string list;
        for (const auto& t : textures) {
            u8 lo[4]{255, 255, 255, 255}, hi[4]{};
            for (size_t p = 0; p < t.rgba.size(); ++p)
                lo[p & 3] = std::min(lo[p & 3], t.rgba[p]), hi[p & 3] = std::max(hi[p & 3], t.rgba[p]);
            list += t.rgba.empty()
                        ? std::format("tex {:x} {}x{} f{} not read (volume, integer format or no blit)\n", t.base, t.w, t.h, t.format)
                        : std::format("tex {:x} {}x{} f{} rgba min {} {} {} {} max {} {} {} {}\n", t.base, t.w, t.h, t.format,
                                      lo[0], lo[1], lo[2], lo[3], hi[0], hi[1], hi[2], hi[3]);
            if (!t.rgba.empty() && WritePng(dir / std::format("tex-{:x}-{}x{}-f{}.png", t.base, t.w, t.h, t.format), t.w, t.h, t.rgba.data()))
                ++textures_written;
        }
        if (!list.empty()) WriteBytes(dir / "textures.txt", list.data(), list.size());
    }

    stats.trace = false;
    stats.stop = ~0ull;
    stats.probe_rect_enable = false;
    stats.trace_spirv_enable = true;
    stats.trace_lines.clear();
    stats.trace_spirv.clear();

    {
        std::scoped_lock lock(mtx);
        info.draws_count.store(draws_written, std::memory_order_release);
        info.targets_count.store(targets_written, std::memory_order_release);
        info.textures_count.store(textures_written, std::memory_order_release);
        if (err_code) SetErrorLocked(err_code, err_text);
        capture_running = false;
        if (screen_pending && !err_code) {
            // Arm swapchain capture only after the traced/stopped frame has finished rendering its targets.
            SetActiveBit(kScreen, true);
        } else if (screen_pending && err_code) {
            screen_pending = false;
            SetActiveBit(kScreen, false);
        }
        UpdateStateLocked();
        if (!screen_pending && !screen_running) info.seq.fetch_add(1, std::memory_order_release);
    }
    cv.notify_all();
}

bool Hold(u64 submit_id, const std::function<void()>& render) {
    std::unique_lock lock(mtx);
    if (const u32 ms = auto_freeze_ms.exchange(0, std::memory_order_acq_rel); ms != 0 && !shutting_down) {
        want_freeze = true;
        steps_left = 0;
        freeze_until = std::chrono::steady_clock::now() + std::chrono::milliseconds(ms);
        SetActiveBit(kToolFrozen, true);
    }
    if (shutting_down) return false;
    const auto take_dump = [] { return (active.fetch_and(~u32(kDumpRequested), std::memory_order_relaxed) & kDumpRequested) != 0; };
    if (!want_freeze && !Wanted(kManualFrozen)) return take_dump();
    if (steps_left > 0) {
        --steps_left;
        resume_us.store(s32(step_dt_us), std::memory_order_relaxed);
        return take_dump();
    }
    held = true;
    info.held_frame.store(submit_id, std::memory_order_release);
    UpdateStateLocked();
    while (steps_left == 0 && !shutting_down) {
        const bool manual = Wanted(kManualFrozen);
        const auto now = std::chrono::steady_clock::now();
        if (want_freeze && now >= freeze_until) {
            want_freeze = false;
            SetActiveBit(kToolFrozen, false);
            if (!manual) Log("LiveFrame: freeze expired, thawing game");
        }
        if (!want_freeze && !manual) break;
        if (capture_pending && !capture_running) {
            lock.unlock();
            render();
            lock.lock();
            continue;
        }
        if (want_freeze) cv.wait_until(lock, std::min(freeze_until, now + std::chrono::milliseconds(50)));
        else cv.wait(lock);
    }
    if (steps_left > 0) --steps_left;
    resume_us.store(s32(step_dt_us), std::memory_order_relaxed);
    held = false;
    UpdateStateLocked();
    return take_dump();
}

void ToggleManualPause() {
    std::scoped_lock lock(mtx);
    if (shutting_down) return;
    SetActiveBit(kManualFrozen, !Wanted(kManualFrozen));
    if (!want_freeze) steps_left = 0;
    cv.notify_all();
}

bool AdvanceManualFrame() {
    std::scoped_lock lock(mtx);
    if (!Wanted(kManualFrozen)) return false;
    ++steps_left;
    cv.notify_all();
    return true;
}

float TakeResumeDt() {
    if (resume_us.load(std::memory_order_relaxed) < 0) return -1.f;
    const s32 us = resume_us.exchange(-1, std::memory_order_relaxed);
    return us < 0 ? -1.f : float(us) * 1e-6f;
}

bool RequestDump() {
    std::scoped_lock lock(mtx);
    if (shutting_down) return false;
    SetActiveBit(kDumpRequested, true);
    if (!Wanted(kManualFrozen)) return false;
    SetActiveBit(kManualFrozen, false);
    if (!want_freeze) steps_left = 0;
    cv.notify_all();
    return true;
}

void Shutdown() {
    {
        std::scoped_lock lock(mtx);
        shutting_down = true;
        auto_freeze_ms.store(0, std::memory_order_release);
        want_freeze = false;
        capture_pending = false;
        screen_pending = false;
        active.store(0, std::memory_order_release);
        UpdateStateLocked();
    }
    cv.notify_all();
}

void Geometry(u32 w, u32 h, s32 ax, s32 ay, u32 aw, u32 ah) {
    info.screen_w.store(w, std::memory_order_relaxed);
    info.screen_h.store(h, std::memory_order_relaxed);
    info.area_x.store(ax, std::memory_order_relaxed);
    info.area_y.store(ay, std::memory_order_relaxed);
    info.area_w.store(aw, std::memory_order_relaxed);
    info.area_h.store(ah, std::memory_order_relaxed);
}

void Screen(u32 w, u32 h, u32 format, u32 texel, const u8* pixels, const Hdr::Output* hdr) {
    std::string dir_str;
    {
        std::scoped_lock lock(mtx);
        if (!screen_pending || screen_running) return;
        dir_str = screen_dir;
        screen_pending = false;
        screen_running = true;
        SetActiveBit(kScreen, false);
        UpdateStateLocked();
    }

    u32 err_code = 0;
    std::string err_text;
    if (!pixels || !w || !h || !texel) {
        err_code = 2;
        err_text = "swapchain unavailable (minimized, fullscreen lost, or no transfer-src)";
    } else {
        const std::filesystem::path dir(dir_str);
        std::error_code ec;
        std::filesystem::create_directories(dir, ec);
        if (ec) {
            err_code = 3;
            err_text = std::format("failed to create output dir: {}", ec.message());
        } else {
            const size_t n = size_t(w) * h;
            std::vector<u8> rgba(n * 4);
            // VkFormat values: R8G8B8A8_UNORM=37, R8G8B8A8_SRGB=43, B8G8R8A8_UNORM=44, B8G8R8A8_SRGB=50,
            // A2R10G10B10_UNORM_PACK32=58, A2B10G10R10_UNORM_PACK32=64, R16G16B16A16_SFLOAT=97.
            if (hdr) {
                Hdr::DecodeCapture(*hdr, pixels, rgba);
            } else if (texel == 4 && (format == 44 || format == 50)) {
                for (size_t i = 0; i < n; ++i) {
                    const u8* s = pixels + i * 4;
                    u8* d = rgba.data() + i * 4;
                    d[0] = s[2], d[1] = s[1], d[2] = s[0], d[3] = 255;
                }
            } else if (texel == 4 && format == 64) {
                for (size_t i = 0; i < n; ++i) {
                    u32 v;
                    std::memcpy(&v, pixels + i * 4, 4);
                    u8* d = rgba.data() + i * 4;
                    d[0] = u8(((v & 0x3FFu) * 255u + 511u) / 1023u);
                    d[1] = u8((((v >> 10) & 0x3FFu) * 255u + 511u) / 1023u);
                    d[2] = u8((((v >> 20) & 0x3FFu) * 255u + 511u) / 1023u);
                    d[3] = 255;
                }
            } else if (texel == 4 && format == 58) {
                for (size_t i = 0; i < n; ++i) {
                    u32 v;
                    std::memcpy(&v, pixels + i * 4, 4);
                    u8* d = rgba.data() + i * 4;
                    d[2] = u8(((v & 0x3FFu) * 255u + 511u) / 1023u);
                    d[1] = u8((((v >> 10) & 0x3FFu) * 255u + 511u) / 1023u);
                    d[0] = u8((((v >> 20) & 0x3FFu) * 255u + 511u) / 1023u);
                    d[3] = 255;
                }
            } else if (texel == 8 && format == 97) {
                for (size_t i = 0; i < n; ++i) {
                    const u16* s = reinterpret_cast<const u16*>(pixels) + i * 4;
                    u8* d = rgba.data() + i * 4;
                    d[0] = FloatTo8(HalfToFloat(s[0]));
                    d[1] = FloatTo8(HalfToFloat(s[1]));
                    d[2] = FloatTo8(HalfToFloat(s[2]));
                    d[3] = 255;
                }
            } else if (texel >= 4) {
                for (size_t i = 0; i < n; ++i) {
                    const u8* s = pixels + i * texel;
                    u8* d = rgba.data() + i * 4;
                    d[0] = s[0], d[1] = s[1], d[2] = s[2], d[3] = 255;
                }
            } else {
                err_code = 5;
                err_text = std::format("unsupported swapchain texel size {}", texel);
            }
            if (!err_code && half_screen.exchange(false) && w >= 2 && h >= 2) {  // the automatic collector's: half size
                const u32 hw = w / 2, hh = h / 2;
                for (u32 y = 0; y < hh; ++y)
                    for (u32 x = 0; x < hw; ++x)
                        for (u32 c = 0; c < 4; ++c) {
                            const u8* a = rgba.data() + ((2 * y) * w + 2 * x) * 4 + c;
                            rgba[(y * hw + x) * 4 + c] = u8((a[0] + a[4] + a[w * 4] + a[w * 4 + 4] + 2) / 4);
                        }
                w = hw, h = hh;
            }
            if (!err_code && !WritePng(dir / "screen.png", w, h, rgba.data())) {
                err_code = 4;
                err_text = "failed to write screen.png";
            }
        }
    }

    {
        std::scoped_lock lock(mtx);
        if (!err_code) {
            info.screen_format.store(format, std::memory_order_release);
            info.screen_w.store(w, std::memory_order_release);
            info.screen_h.store(h, std::memory_order_release);
        } else {
            SetErrorLocked(err_code, err_text);
        }
        screen_running = false;
        UpdateStateLocked();
        if (!capture_pending && !capture_running) info.seq.fetch_add(1, std::memory_order_release);
    }
    cv.notify_all();
}

void TriggerFreeze(u32 timeout_ms) {
    const u32 ms = std::clamp(timeout_ms ? timeout_ms : 60000u, 1000u, 300000u);
    auto_freeze_ms.store(ms, std::memory_order_release);
    SetActiveBit(kToolFrozen, true);
}
} // namespace Gow3::LiveFrame

#ifdef _WIN32
#define GOW3_EXPORT extern "C" __declspec(dllexport)
#else
#define GOW3_EXPORT extern "C" __attribute__((visibility("default")))
#endif

GOW3_EXPORT const void* gow3_frame() { return &Gow3::LiveFrame::info; }

GOW3_EXPORT u64 gow3_frame_request() {
    using namespace Gow3::LiveFrame;
    if (!Gow3::DebugEnabled()) return 0;  // the live tools act only in debug runs
    std::scoped_lock lock(mtx);
    const Request req = request;
    // A freeze or step holds until thawed, or for freeze_timeout_ms (1 s to 1 h) when given.
    const auto now = std::chrono::steady_clock::now();
    const auto until = req.freeze_timeout_ms ? now + std::chrono::milliseconds(std::clamp(req.freeze_timeout_ms, 1000u, 3600000u))
                                             : std::chrono::steady_clock::time_point::max();
    if (req.flags & kOpFreeze) {
        auto_freeze_ms.store(0, std::memory_order_release);
        want_freeze = true;
        steps_left = 0;
        freeze_until = until;
        SetActiveBit(kToolFrozen, true);
    } else if (req.flags & kOpThaw) {
        auto_freeze_ms.store(0, std::memory_order_release);
        want_freeze = false;
        steps_left = 0;
        step_dt_us = 0;
        SetActiveBit(kToolFrozen, false);
    } else if (req.flags & kOpStep) {
        auto_freeze_ms.store(0, std::memory_order_release);
        want_freeze = true;
        steps_left = std::max(1u, req.step_count);
        step_dt_us = std::min(req.step_dt_us, 1000000u);
        freeze_until = until;
        SetActiveBit(kToolFrozen, true);
    }

    if (req.flags & kOpCapture) {
        if (capture_pending || capture_running || screen_pending || screen_running) {
            SetErrorLocked(1, "capture already in progress");
            UpdateStateLocked();
            return 0;
        }
        const std::string out_dir(req.out_dir, strnlen(req.out_dir, sizeof(req.out_dir)));
        if (out_dir.empty()) {
            SetErrorLocked(6, "empty output directory");
            UpdateStateLocked();
            return 0;
        }
        const bool want_cap = (req.flags & (kWantDraws | kWantTargets | kWantTextures | kWantSpirv | kWantProbe)) != 0;
        const bool want_scr = (req.flags & kWantScreen) != 0;
        if (!want_cap && !want_scr) {
            SetErrorLocked(7, "capture requested with no outputs");
            UpdateStateLocked();
            return 0;
        }
        SetErrorLocked(0, "");
        active_req = req;
        if (want_cap) {
            capture_pending = true;
            SetActiveBit(kCapture, true);
        }
        if (want_scr) {
            screen_dir = out_dir;
            screen_pending = true;
            if (!want_cap) SetActiveBit(kScreen, true);
        }
        if (want_freeze) freeze_until = std::max(freeze_until, until);  // a capture never shortens the freeze
        UpdateStateLocked();
        cv.notify_all();
        return info.seq.load(std::memory_order_acquire) + 1;
    }

    SetErrorLocked(0, "");
    UpdateStateLocked();
    cv.notify_all();
    return info.seq.load(std::memory_order_acquire);
}

namespace Gow3::LiveFrame {
namespace {
// The request the tools write through gow3_frame(), filled here instead, then the export's own handling.
u64 Ask(u32 flags, u32 steps, const char* dir) {
    {
        std::scoped_lock lock(mtx);
        request = {};
        request.flags = flags, request.step_count = steps, request.freeze_timeout_ms = 60000;
        if (dir) std::snprintf(request.out_dir, sizeof(request.out_dir), "%s", dir);
    }
    return gow3_frame_request();
}
template <class F> bool WaitFor(F done, u32 timeout_ms) {
    const auto until = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (!done())
        if (std::chrono::steady_clock::now() >= until) return false;
        else std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return true;
}
} // namespace

bool Held() { return info.state.load(std::memory_order_acquire) & kStateHeld; }
bool AutoCapture(u32 what, const char* dir, u32 timeout_ms) {
    half_screen.store(true);
    const u64 seq = Ask(kOpCapture | what, 0, dir);
    return seq && WaitFor([&] {
        return info.seq.load(std::memory_order_acquire) >= seq && !(info.state.load(std::memory_order_acquire) & (kStateCaptureBusy | kStateScreenBusy));
    }, timeout_ms);
}
bool AutoStep(u32 n, u32 timeout_ms) {
    const u64 before = info.held_frame.load(std::memory_order_acquire);
    Ask(kOpStep, n, nullptr);
    return WaitFor([&] { return Held() && info.held_frame.load(std::memory_order_acquire) >= before + n; }, timeout_ms);
}
void AutoThaw() { Ask(kOpThaw, 0, nullptr); }
} // namespace Gow3::LiveFrame
