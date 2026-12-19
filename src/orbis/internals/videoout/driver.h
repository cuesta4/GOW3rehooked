// SPDX-FileCopyrightText: Copyright 2024 shadPS4 Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include "orbis/common/debug.h"
#include "orbis/common/polyfill_thread.h"
#include "orbis/internals/videoout/video_out.h"

#include <condition_variable>
#include <atomic>
#include <memory>
#include <mutex>
#include <queue>

namespace Libraries::VideoOut {

struct VideoOutPort {
    SceVideoOutResolutionStatus resolution;
    std::array<VideoOutBuffer, MaxDisplayBuffers> buffer_slots;
    std::array<u64, MaxDisplayBuffers> buffer_labels; // should be contiguous in memory
    static_assert(sizeof(buffer_labels[0]) == 8u);
    std::array<BufferAttributeGroup, MaxDisplayBufferGroups> groups;
    FlipStatus flip_status;
    SceVideoOutVblankStatus vblank_status;
    std::vector<Kernel::OrbisKernelEqueue> flip_events;
    std::vector<Kernel::OrbisKernelEqueue> vblank_events;
    std::mutex vo_mutex;
    std::mutex port_mutex;
    std::condition_variable vo_cv;
    std::condition_variable vblank_cv;
    std::atomic<int> flip_rate{0};
    int prev_index = -1;
    std::atomic<bool> is_open{false};
    bool is_hdr = false;

    s32 FindFreeGroup() const {
        s32 index = 0;
        while (static_cast<size_t>(index) < groups.size() && groups[index].is_occupied) {
            index++;
        }
        return index;
    }

    bool IsVoLabel(const u64* address) const {
        const u64* start = &buffer_labels[0];
        const u64* end = &buffer_labels[MaxDisplayBuffers - 1];
        return address >= start && address <= end;
    }

    void WaitVoLabel(auto&& pred) {
        std::unique_lock lk{vo_mutex};
        vo_cv.wait(lk, pred);
    }

    void SignalVoLabel() {
        std::scoped_lock lk{vo_mutex};
        vo_cv.notify_one();
    }

    [[nodiscard]] int NumRegisteredBuffers() const {
        return std::count_if(buffer_slots.cbegin(), buffer_slots.cend(),
                             [](auto& buffer) { return buffer.group_index != -1; });
    }
};

struct ServiceThreadParams {
    u32 unknown;
    bool set_priority;
    u32 priority;
    bool set_affinity;
    u64 affinity;
};

class VideoOutDriver {
public:
    VideoOutDriver(u32 width, u32 height);
    ~VideoOutDriver();

    int Open(const ServiceThreadParams* params);
    void Close(s32 handle);

    VideoOutPort* GetPort(s32 handle);

    int RegisterBuffers(VideoOutPort* port, s32 startIndex, void* const* addresses, s32 bufferNum,
                        const BufferAttribute* attribute);
    int UnregisterBuffers(VideoOutPort* port, s32 attributeIndex);
    int ChangeBufferAttribute(VideoOutPort* port, s32 bufferIndex,
                              const BufferAttribute* attribute);

    bool SubmitFlip(VideoOutPort* port, s32 index, s64 flip_arg, bool is_eop = false);

    // Guest vblank period in nanoseconds: the nominal one, or the display's while the flips are locked to it.
    s64 VblankPeriod() const { return vblank_period.load(std::memory_order_relaxed); }
    // Waits until the main port's vblank count reaches `count` or `timeout` passes; returns the count.
    u64 WaitVblank(u64 count, std::chrono::nanoseconds timeout);

private:
    struct Request {
        VideoOutPort* port;
        s64 flip_arg;
        s32 index;
        bool eop;
        bool cinematic;
        u64 frame_id;
        u64 submit{};  // GpuThread::FlipSubmit
        u64 work{};    // GpuThread::FlipWork
        std::chrono::steady_clock::time_point at{};
    };

    void CompleteFlip(const Request& req); // flip status, events and labels
    void SubmitFlipInternal(VideoOutPort* port, s32 index, s64 flip_arg, bool is_eop = false);
    void VblankThread(const std::stop_token& token);

    struct CompleteGate {
        std::mutex m;
        bool alive = true;
    };
    std::shared_ptr<CompleteGate> complete_gate = std::make_shared<CompleteGate>();
    std::mutex mutex;
    VideoOutPort main_port{};
#ifndef _WIN32
    std::atomic<u32> flip_notifications{};
#endif
    std::atomic<s64> vblank_period{};
    std::jthread vblank_thread;
    std::queue<Request> requests;
};

} // namespace Libraries::VideoOut
