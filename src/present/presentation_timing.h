// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <vulkan/vulkan.h>
#include "present/display_pacer.h"

struct SDL_Window;
namespace Gow3::Presenter {
class PresentationTiming {
public:
    // `present_wait`, `present_wait2`: the device extensions are enabled. `synced`: presents wait for a refresh (FIFO or mailbox).
    PresentationTiming(VkDevice device, SDL_Window* window, s64 period, bool present_wait, bool present_wait2, bool reflex, bool vrr,
                       bool synced);
    ~PresentationTiming();
    // `wait2`: the swapchain was created for VK_KHR_present_id2/present_wait2 (else VK_KHR_present_wait, if enabled).
    void Attach(VkSwapchainKHR swapchain, bool wait2);
    void UpdateDisplay(SDL_Window* window);
    void Detach();
    // One frame in the display's queue: waits until it shows the last one presented. More only add latency, and once the GPU
    // waits for their images, nothing drains them.
    void AwaitDisplayed();
    VkResult Acquire(VkSemaphore semaphore, VkFence available, u32* index);
    bool DisplaySlowerThanGuest() const { return nominal.load(std::memory_order_acquire) > period + period / 200; }
    VkResult PaceAndPresent(VkQueue queue, VkFence fence, const VkPresentInfoKHR& present,
                            u64 id, s64 latch, s64 acquire_ns, s64 acquired, bool reserve, std::mutex& queue_mutex);
    bool ReflexActive() const { return reflex_active.load(std::memory_order_acquire); }
    // With variable refresh Reflex alone paces the frames; on a fixed refresh rate they also lock to the display.
    bool ReflexPaces() const { return variable && ReflexActive(); }
    void BeginInput(bool paced);  // paced: the frame loop itself waits for the flips (GpuThread::AwaitQueue)
    u64 EndSimulation();
    void Marker(u64 id, VkLatencyMarkerNV marker);
    s64 TakeCorrection() { return correction.exchange(0, std::memory_order_acq_rel); }
    bool Locked() const { return locked.load(std::memory_order_acquire); }
    static s64 Now();
private:
    void Feedback(const std::stop_token& token);
    void VblankMonitor(const std::stop_token& token);
    VkResult WaitPresent(u64 id) const;
    s64 NextVblank(s64 after) const;  // 0 without steady vblanks
    s64 NearestVblank(s64 time) const;  // `time` without steady vblanks
    void DisableReflex();
    s64 Pace(VkFence fence, s64 latch, s64 acquire_ns);
    struct Sample { u64 generation, id; s64 latch, ready, submitted; bool reserve; };
    VkDevice device;
    s64 period;
    std::atomic<bool> variable;  // VRR option, or the display follows the frames anyway (the vblank monitor finds out)
    PFN_vkWaitForPresentKHR wait_present{};
    PFN_vkVoidFunction wait_present2{};  // vkWaitForPresent2KHR (older headers lack its type)
    std::atomic<bool> swapchain_wait2{};  // written under handle_mutex
    int timing_source = -1;              // logged when it changes
    PFN_vkSetLatencySleepModeNV set_sleep_mode{};
    PFN_vkLatencySleepNV latency_sleep{};
    PFN_vkSetLatencyMarkerNV set_marker{};
    VkSemaphore sleep_semaphore{};
    std::atomic<bool> reflex_active{};
    std::atomic<u64> frame_id{}, present_count{};
    u64 sleep_value{}, next_frame{}, slept_present = ~u64{};
    std::mutex input_mutex;
    ::Vulkan::DisplayPacer display;
    ::Vulkan::VrrPacer pacer;
    std::atomic<bool> locked{}, congested{};
    std::atomic<s64> correction{}, nominal{};
    std::mutex handle_mutex;
    VkSwapchainKHR swapchain{};
    u64 generation{};
    std::mutex mutex;
    std::condition_variable_any cv;
    Sample pending{};
    std::condition_variable displayed;
    bool awaiting{}, stalled{};  // under mutex: a present not shown yet; the display stopped showing them (no window), so don't wait
    s64 shown_at{};              // under mutex: in the future when estimated (the vblank monitor)
    // Windows, fixed refresh rate: the display's vblanks from the kernel display driver, phase-locked.
    void* hwnd{};
    std::atomic<u32> display_epoch{};
    std::atomic<s64> vblank_phase{}, vblank_period{};
    std::jthread vblank_monitor;
    std::jthread feedback;
};
s64 TakeVblankCorrection();
}
