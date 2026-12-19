// SPDX-License-Identifier: GPL-2.0-or-later
#include "present/presentation_timing.h"
#include "gpu/device.h"
#include "present/window.h"
#include <SDL3/SDL.h>
#include <algorithm>
#include <bit>
#include <cstdlib>
#include <string>
#include <utility>
#include <immintrin.h>
#include <mutex>
#include "orbis/common/thread.h"
#include "main/host.h"
#include "debug/latency_probe.h"
#ifdef _WIN32
#include <windows.h>
#endif

namespace Gow3::Presenter {
#ifdef _WIN32
// G-Sync can be on in the NVIDIA driver with the game's VRR option off. Takes some 7 ms.
static bool InVrrMode(const WCHAR* gdi_device) {
    struct VrrInfo { u32 version = sizeof(VrrInfo) | 1u << 16, flags{}, reserved[4]{}; };  // NV_GET_VRR_INFO_V1
    const HMODULE nvapi = LoadLibraryExW(L"nvapi64.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
    const auto query = nvapi ? reinterpret_cast<void* (*)(u32)>(GetProcAddress(nvapi, "nvapi_QueryInterface")) : nullptr;
    if (!query) return false;
    const auto initialize = reinterpret_cast<int (*)()>(query(0x0150E828));                          // NvAPI_Initialize
    const auto display_id = reinterpret_cast<int (*)(const char*, u32*)>(query(0xAE457190));         // NvAPI_DISP_GetDisplayIdByDisplayName
    const auto vrr_info = reinterpret_cast<int (*)(u32, VrrInfo*)>(query(0xDF8FDA57));               // NvAPI_Disp_GetVRRInfo
    if (!initialize || !display_id || !vrr_info || initialize() != 0) return false;
    char name[CCHDEVICENAME]{};
    std::copy_n(gdi_device, CCHDEVICENAME - 1, name);  // ASCII: \\.\DISPLAY1
    u32 id{};
    VrrInfo info;
    if (display_id(name, &id) != 0 || vrr_info(id, &info) != 0) return false;
    Log("Display: NVIDIA variable refresh flags " + std::to_string(info.flags));
    return info.flags >> 4 & 1;  // bIsDisplayInVRRMode
}
#endif
s64 PresentationTiming::Now() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
PresentationTiming::PresentationTiming(VkDevice d, SDL_Window* window, s64 period, bool supported, bool supported2, bool reflex, bool vrr,
                                       [[maybe_unused]] bool synced)
    : device(d), period(period), variable(vrr), display(period), pacer(period) {
    UpdateDisplay(window);
    if (supported) wait_present = reinterpret_cast<PFN_vkWaitForPresentKHR>(vkGetDeviceProcAddr(device, "vkWaitForPresentKHR"));
    if (supported2) wait_present2 = vkGetDeviceProcAddr(device, "vkWaitForPresent2KHR");
    if (reflex) {
        set_sleep_mode = reinterpret_cast<PFN_vkSetLatencySleepModeNV>(vkGetDeviceProcAddr(device, "vkSetLatencySleepModeNV"));
        latency_sleep = reinterpret_cast<PFN_vkLatencySleepNV>(vkGetDeviceProcAddr(device, "vkLatencySleepNV"));
        set_marker = reinterpret_cast<PFN_vkSetLatencyMarkerNV>(vkGetDeviceProcAddr(device, "vkSetLatencyMarkerNV"));
        const VkSemaphoreTypeCreateInfo type{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_TYPE_CREATE_INFO, .semaphoreType = VK_SEMAPHORE_TYPE_TIMELINE};
        const VkSemaphoreCreateInfo info{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO, .pNext = &type};
        if (!set_sleep_mode || !latency_sleep || !set_marker || vkCreateSemaphore(device, &info, nullptr, &sleep_semaphore) != VK_SUCCESS)
            Log("NVIDIA Reflex: initialization failed; using normal presentation pacing");
    }
#ifdef _WIN32
    // A fixed refresh rate: the display's refreshes from the kernel display driver. They time the frames a present wait sees
    // shown (NVIDIA reports one 1 to 3 ms late), and estimate them without one (older AMD drivers).
    if (!vrr && synced &&
        (hwnd = SDL_GetPointerProperty(SDL_GetWindowProperties(window), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr)))
        vblank_monitor = std::jthread([this](const std::stop_token& token) { VblankMonitor(token); });
#endif
    if (wait_present || wait_present2 || vblank_monitor.joinable())
        feedback = std::jthread([this](const std::stop_token& token) { Feedback(token); });
}
void PresentationTiming::UpdateDisplay(SDL_Window* window) {
    const auto* mode = SDL_GetCurrentDisplayMode(SDL_GetDisplayForWindow(window));
    nominal.store(mode && mode->refresh_rate > 0 ? s64(1'000'000'000. / mode->refresh_rate) : 0, std::memory_order_release);
    display_epoch.fetch_add(1, std::memory_order_release);  // the vblank monitor reopens the window's display
}
// Polls the swapchain's wait for present `id` (VK_SUCCESS without one: the vblank monitor estimates it). Under handle_mutex.
VkResult PresentationTiming::WaitPresent(u64 id) const {
#ifdef VK_KHR_present_wait2
    if (swapchain_wait2) {
        const VkPresentWait2InfoKHR info{.sType = VK_STRUCTURE_TYPE_PRESENT_WAIT_2_INFO_KHR, .presentId = id, .timeout = 0};
        return reinterpret_cast<PFN_vkWaitForPresent2KHR>(wait_present2)(device, swapchain, &info);
    }
#endif
    return wait_present ? wait_present(device, swapchain, id, 0) : VK_SUCCESS;
}
s64 PresentationTiming::NearestVblank(s64 time) const {
    const s64 phase = vblank_phase.load(std::memory_order_acquire), p = vblank_period.load(std::memory_order_acquire);
    if (!phase || p <= 0) return time;
    const s64 offset = time - phase + p / 2;
    return phase + (offset >= 0 ? offset / p : -((p - 1 - offset) / p)) * p;
}
s64 PresentationTiming::NextVblank(s64 after) const {
    const s64 phase = vblank_phase.load(std::memory_order_acquire), p = vblank_period.load(std::memory_order_acquire);
    if (!phase || p <= 0) return 0;
    return phase + (after >= phase ? (after - phase + p - 1) / p : -((phase - after) / p)) * p;
}
void PresentationTiming::VblankMonitor(const std::stop_token& token) {
#ifdef _WIN32
    Common::SetCurrentThreadName("GOW3 display vblank");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Critical);  // the wake-up time is the timestamp
    // d3dkmthk.h's D3DKMT_OPENADAPTERFROMGDIDISPLAYNAME, D3DKMT_WAITFORVERTICALBLANKEVENT and D3DKMT_CLOSEADAPTER.
    struct OpenAdapter { WCHAR device[32]; UINT adapter; LUID luid; UINT source; };
    struct WaitVblank { UINT adapter, device, source; };
    const HMODULE gdi = LoadLibraryW(L"gdi32.dll");
    const auto open = reinterpret_cast<LONG(APIENTRY*)(OpenAdapter*)>(GetProcAddress(gdi, "D3DKMTOpenAdapterFromGdiDisplayName"));
    const auto wait = reinterpret_cast<LONG(APIENTRY*)(const WaitVblank*)>(GetProcAddress(gdi, "D3DKMTWaitForVerticalBlankEvent"));
    const auto close = reinterpret_cast<LONG(APIENTRY*)(const UINT*)>(GetProcAddress(gdi, "D3DKMTCloseAdapter"));
    if (!open || !wait || !close) return Log("Display vblank monitor unavailable: no D3DKMT entry points");
    OpenAdapter adapter{};
    u32 epoch = ~0u, late = 0, steady = 0;  // steady: which of the last 32 wake-ups came one refresh after the one before
    s64 phase = 0, p = 0, last = 0, opened = 0;
    bool asked = false;
    const auto reset = [&] {
        if (adapter.adapter) close(&adapter.adapter);
        adapter = {}; phase = 0; last = 0; steady = 0;
        vblank_phase.store(0, std::memory_order_release);
    };
    while (!token.stop_requested()) {
        if (const u32 e = display_epoch.load(std::memory_order_acquire); e != epoch || !adapter.adapter) {
            reset(); epoch = e; opened = Now();
            MONITORINFOEXW info{};
            info.cbSize = sizeof(info);
            if (GetMonitorInfoW(MonitorFromWindow(static_cast<HWND>(hwnd), MONITOR_DEFAULTTONEAREST), &info)) {
                std::copy_n(info.szDevice, CCHDEVICENAME, adapter.device);
                if (open(&adapter) != 0) adapter.adapter = 0;
            }
            if (!adapter.adapter) { std::this_thread::sleep_for(std::chrono::seconds(1)); continue; }
        }
        const WaitVblank request{adapter.adapter, 0, adapter.source};
        if (wait(&request) != 0) { reset(); std::this_thread::sleep_for(std::chrono::milliseconds(100)); continue; }
        const s64 now = Now(), nominal_p = nominal.load(std::memory_order_acquire);
        if (nominal_p <= 0) continue;
        const s64 gap = now - std::exchange(last, now);
        if (gap < nominal_p / 4) continue;  // the event can wake twice for one refresh
        steady = steady << 1 | u32(std::abs(gap - nominal_p) <= nominal_p / 8);
        // Phase and period locked to the wake-ups, which are a few microseconds late: skip a much later one, start over
        // after several, missed vblanks or a mode change.
        const s64 n = phase ? (now - phase + p / 2) / p : 0, error = n ? now - (phase + n * p) : 0;
        if (n && n <= 4 && std::abs(error) > p / 8 && ++late < 8) continue;
        if (!n || n > 4 || late >= 8 || std::abs(p - nominal_p) > nominal_p / 100) {
            phase = now; p = nominal_p;
        } else {
            phase += n * p + error / 16;
            p += error / (64 * n);
        }
        late = 0;
        vblank_period.store(p, std::memory_order_release);
        // With variable refresh on in the driver the vblanks follow the frames: there is no grid to lock to.
        vblank_phase.store(std::popcount(steady) >= 28 && !variable ? phase : 0, std::memory_order_release);
        if (asked || std::popcount(steady) >= 28 || now - opened < 1'000'000'000) continue;
        asked = true;  // once a run
        if (InVrrMode(adapter.device)) {
            std::scoped_lock lock(handle_mutex);
            variable = true; locked = false; congested = false; correction = 0;
            Log("Display: variable refresh is on in the driver; frames no longer wait for the display");
        }
    }
    reset();
#else
    (void)token;
#endif
}
PresentationTiming::~PresentationTiming() {
    feedback.request_stop(); cv.notify_all();
    if (feedback.joinable()) feedback.join();
    if (sleep_semaphore) vkDestroySemaphore(device, sleep_semaphore, nullptr);
}
void PresentationTiming::Attach(VkSwapchainKHR handle, bool wait2) {
    std::unique_lock lock(handle_mutex);
    swapchain = handle; ++generation; pacer.Reset(); locked = false; congested = false; correction = 0;
    swapchain_wait2 = wait2 && wait_present2;
    static constexpr const char* sources[] = {"none", "display vblanks (D3DKMT)", "VK_KHR_present_wait", "VK_KHR_present_wait2"};
    const int source = swapchain_wait2 ? 3 : wait_present ? 2 : vblank_monitor.joinable() ? 1 : 0;
    if (std::exchange(timing_source, source) != source) Log(std::string("Display timing: ") + sources[source]);
    if (sleep_semaphore && (swapchain_wait2 || wait_present)) {
        const VkLatencySleepModeInfoNV mode{.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV,
            .lowLatencyMode = VK_TRUE, .lowLatencyBoost = VK_TRUE};
        const bool enabled = set_sleep_mode(device, swapchain, &mode) == VK_SUCCESS;
        reflex_active.store(enabled, std::memory_order_release);
        Log(enabled ? "NVIDIA Reflex enabled" : "NVIDIA Reflex unavailable on swapchain; using normal presentation pacing");
    }
}
void PresentationTiming::Detach() {
    std::unique_lock lock(handle_mutex);
    reflex_active.store(false, std::memory_order_release);
    frame_id.store(0, std::memory_order_release);
    swapchain = VK_NULL_HANDLE; ++generation; locked = false; correction = 0;
}
void PresentationTiming::Marker(u64 id, VkLatencyMarkerNV marker) {
    if (!id || !ReflexActive()) return;
    std::scoped_lock guard(handle_mutex);
    if (!swapchain || !ReflexActive()) return;
    const VkSetLatencyMarkerInfoNV info{.sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV, .presentID = id, .marker = marker};
    set_marker(device, swapchain, &info);
}
void PresentationTiming::DisableReflex() {
    std::scoped_lock guard(handle_mutex);
    if (!reflex_active.exchange(false, std::memory_order_acq_rel)) return;
    frame_id.store(0, std::memory_order_release);
    if (swapchain) {
        const VkLatencySleepModeInfoNV mode{.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_MODE_INFO_NV};
        set_sleep_mode(device, swapchain, &mode);
    }
    Log("NVIDIA Reflex sleep failed; using normal presentation pacing");
}
void PresentationTiming::BeginInput(bool paced) {
    if (!ReflexActive()) return;
    std::scoped_lock input_guard(input_mutex);
    const u64 present = present_count.load(std::memory_order_acquire);
    // Reflex sleeps once a present. The input can come again before one: for the next frame, which still needs its id (the
    // display's feedback follows the ids), or polled twice for the same frame.
    // Locked to the display with the frame loop waiting for the flips, its sleep has no queue to avoid.
    const bool sleep = present != slept_present && !(paced && Locked());
    if (!sleep && frame_id.load(std::memory_order_acquire)) return;
    u64 epoch{}, value{};
    if (sleep) {
        std::scoped_lock guard(handle_mutex);
        if (!swapchain || !ReflexActive()) return;
        epoch = generation;
        value = ++sleep_value;
        const VkLatencySleepInfoNV info{.sType = VK_STRUCTURE_TYPE_LATENCY_SLEEP_INFO_NV, .signalSemaphore = sleep_semaphore, .value = value};
        const VkResult sleep_result = latency_sleep(device, swapchain, &info);
        if (sleep_result == VK_ERROR_DEVICE_LOST) {
            Window::CloseOnDeviceLost("vkLatencySleepNV failed: -4");
            return;
        }
        if (sleep_result != VK_SUCCESS) value = 0;
        slept_present = present;
    }
    if (sleep && !value) return DisableReflex();
    const VkSemaphoreWaitInfo wait{.sType = VK_STRUCTURE_TYPE_SEMAPHORE_WAIT_INFO, .semaphoreCount = 1, .pSemaphores = &sleep_semaphore, .pValues = &value};
    if (const VkResult wait_result = sleep ? vkWaitSemaphores(device, &wait, 100'000'000) : VK_SUCCESS; wait_result != VK_SUCCESS) {
        if (wait_result == VK_ERROR_DEVICE_LOST) {
            Window::CloseOnDeviceLost("vkWaitSemaphores (Reflex) failed: -4");
            return;
        }
        return DisableReflex();
    }
    if (sleep) LatencyProbe::Trace('R', 0, paced);
    std::scoped_lock guard(handle_mutex);
    if (!swapchain || !ReflexActive() || (sleep && generation != epoch)) return;
    const u64 id = ++next_frame;
    const VkSetLatencyMarkerInfoNV start{.sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV, .presentID = id, .marker = VK_LATENCY_MARKER_SIMULATION_START_NV};
    const VkSetLatencyMarkerInfoNV input{.sType = VK_STRUCTURE_TYPE_SET_LATENCY_MARKER_INFO_NV, .presentID = id, .marker = VK_LATENCY_MARKER_INPUT_SAMPLE_NV};
    set_marker(device, swapchain, &start);
    set_marker(device, swapchain, &input);
    frame_id.store(id, std::memory_order_release);
}
u64 PresentationTiming::EndSimulation() {
    const u64 id = frame_id.exchange(0, std::memory_order_acq_rel);
    Marker(id, VK_LATENCY_MARKER_SIMULATION_END_NV);
    return id;
}
void PresentationTiming::AwaitDisplayed() {
    if (variable || !feedback.joinable()) return;
    const s64 limit = 2 * std::max(period, nominal.load(std::memory_order_acquire));
    s64 shown;
    {
        std::unique_lock lock(mutex);
        if (stalled) return;
        stalled = !displayed.wait_for(lock, std::chrono::nanoseconds(limit), [&] { return !awaiting; });
        shown = shown_at;
    }
    if (const s64 left = shown - Now(); left > 0 && left < limit) Common::AccurateSleep(std::chrono::nanoseconds(left), nullptr, false);
}
VkResult PresentationTiming::Acquire(VkSemaphore semaphore, VkFence available, u32* index) {
    std::scoped_lock guard(handle_mutex);
    return vkAcquireNextImageKHR(device, swapchain, UINT64_MAX, semaphore, available, index);
}
VkResult PresentationTiming::PaceAndPresent(VkQueue queue, VkFence fence, const VkPresentInfoKHR& present,
                                            u64 id, s64 latch, s64 acquire_ns, s64 acquired, bool reserve, std::mutex& queue_mutex) {
    const bool reflex = ReflexPaces();
    const s64 ready = reflex ? 0 : Pace(fence, latch, acquire_ns);
    Marker(id, VK_LATENCY_MARKER_PRESENT_START_NV);
    VkResult result;
    {
        std::scoped_lock guard(handle_mutex);
        s64 submitted;
        {
            std::scoped_lock queue_guard(queue_mutex);
            submitted = Now();
            result = vkQueuePresentKHR(queue, &present);
        }
        if (result == VK_SUCCESS || result == VK_SUBOPTIMAL_KHR) {
            present_count.fetch_add(1, std::memory_order_release);
            if (!reflex && latch) {
                pacer.Submitted(submitted);
                if (feedback.joinable() && id) {
                    // Only the newest pending request matters after a stall.
                    std::scoped_lock lock(mutex);
                    pending = {generation, id, latch, ready ? latch + std::max<s64>(ready - acquired, 1) : 0, submitted, reserve};
                    awaiting = true;
                    cv.notify_one();
                }
            }
        }
    }
    Marker(id, VK_LATENCY_MARKER_PRESENT_END_NV);
    return result;
}
s64 PresentationTiming::Pace(VkFence fence, s64 latch, s64 acquire_ns) {
    if (!latch) { pacer.Reset(); return 0; }
    if (acquire_ns >= period / 2 || congested.load(std::memory_order_acquire))
        // Frames queue in the display. One the GPU finishes soon tells the feedback so, which then drains the queue.
        return vkWaitForFences(device, 1, &fence, VK_TRUE, u64(period * 3 / 4)) == VK_SUCCESS ? Now() : 0;
    if (locked.load(std::memory_order_acquire)) {
        pacer.Reset();
        if (vkWaitForFences(device, 1, &fence, VK_TRUE, u64(period)) == VK_SUCCESS) return Now();
        locked = false;
        return 0;
    }
    const s64 deadline = pacer.Plan(latch, variable);
    if (!deadline) return 0;
    const auto timeout = u64(std::max<s64>(deadline - Now(), 0));
    if (vkWaitForFences(device, 1, &fence, VK_TRUE, timeout) != VK_SUCCESS) return 0;
    const s64 ready = Now();
    const s64 due = pacer.Ready(ready);
    constexpr s64 spin = 400'000;
    if (due - ready > spin) Common::AccurateSleep(std::chrono::nanoseconds(due - ready - spin), nullptr, false);
    while (due && Now() < due) _mm_pause();
    return ready;
}
void PresentationTiming::Feedback(const std::stop_token& token) {
    Common::SetCurrentThreadName("GOW3 display timing");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Critical);  // the poll that sees a frame shown is its timestamp
    u64 epoch{}; s64 last{}; u32 backlog{};
    while (!token.stop_requested()) {
        Sample sample;
        { std::unique_lock lock(mutex); if (!cv.wait(lock, token, [&] { return pending.id != 0; })) return;
          sample = std::exchange(pending, {}); }
        const s64 timeout = Now() + 50'000'000;
        s64 displayed_ns = 0;
        while (!token.stop_requested()) {
            // No refresh can have shown the frame before the first one after its present. A poll holds the swapchain's lock, and
            // one right after the present kept the next frame's input waiting for it, about 1 ms.
            if (const s64 now = Now(), next = NextVblank(now), previous = next - vblank_period.load(std::memory_order_acquire);
                next && (wait_present || swapchain_wait2) && (previous < sample.submitted || now - previous > 2'500'000))
                Common::AccurateSleep(std::chrono::nanoseconds(next + 50'000 - now), nullptr, false);
            {
                std::scoped_lock guard(handle_mutex);
                if (!swapchain || sample.generation != generation || ReflexPaces()) break;
                if (epoch != generation) { display.Reset(); epoch = generation; last = 0; backlog = 0; }
                display.SetNominalDisplayPeriod(nominal.load(std::memory_order_acquire));
                const s64 polled = Now();
                auto result = WaitPresent(sample.id);
                if (result == VK_ERROR_DEVICE_LOST) {
                    // Mesa on X11 can report a zero-timeout poll as device loss. Submits still catch a real loss.
                    if (!Vulkan::Get().mesa_x11) {
                        Window::CloseOnDeviceLost(swapchain_wait2 ? "vkWaitForPresent2KHR failed: -4" : "vkWaitForPresentKHR failed: -4");
                        return;
                    }
                    result = VK_TIMEOUT;
                }
                // Without a present wait, the frame shows at the display's first refresh after its present (FIFO).
                const s64 seen = Now(), shown = wait_present || swapchain_wait2 ? NearestVblank(seen) : NextVblank(sample.submitted + 300'000);
                if (result != VK_TIMEOUT || seen - polled > 100'000) LatencyProbe::Trace('W', seen - polled, result == VK_TIMEOUT);
                if (result != VK_TIMEOUT) LatencyProbe::Trace('L', seen - shown);
                if (!shown) {  // no steady vblanks: the flips keep their own schedule
                    display.Reset(); locked = false; correction = 0; congested = false; backlog = 0; last = 0;
                    break;
                }
                if (result != VK_TIMEOUT || seen >= timeout) {
                    if (result != VK_SUCCESS || shown - sample.latch > 250'000'000) {
                        display.Reset(); locked = false; correction = 0; congested = false; backlog = 0; last = 0;
                    } else {
                        if (last && shown - last > 250'000'000) {
                            display.Reset(); locked = false; correction = 0; backlog = 0;
                        }
                        last = displayed_ns = shown;
                        LatencyProbe::Displayed(shown - sample.submitted);
                        // Even an unpaced frame can show that the queue has drained.
                        backlog = (backlog << 1) | u32(shown - sample.submitted >= period);
                        const bool behind = std::popcount(backlog & 15u) >= 2;
                        congested.store(behind, std::memory_order_release);
                        // Behind with the GPU on time: only the display's queue is late, and the pacer drains it.
                        if (!variable && sample.ready) {
                            const auto adjustment = display.AddSample(sample.latch, sample.ready, sample.submitted, shown, sample.reserve);
                            locked.store(adjustment.locked, std::memory_order_release);
                            correction.fetch_add(adjustment.correction_ns, std::memory_order_acq_rel);
                        }
                    }
                    break;
                }
            }
            Common::AccurateSleep(std::chrono::microseconds(200), nullptr, false);
        }
        {
            std::scoped_lock lock(mutex);
            if (!pending.id) awaiting = false;
            if (displayed_ns) stalled = false, shown_at = displayed_ns;
        }
        displayed.notify_one();
    }
}
}
