// SPDX-License-Identifier: GPL-2.0-or-later
// Pair the main camera's unjittered matrices and applied jitter with the guest submission.
#pragma once
#include <atomic>
#include <cstdint>
#include <mutex>

namespace Gow3::DlaaCapture {
struct Snapshot {
    std::uint64_t seq = 0;
    float cur[16]{};
    float prev[16]{};
    float projection_y{}, projection_z{}, projection_w{}, projection_offset{};  // P[5], P[10], P[11], P[14]
    float jitter_x{}, jitter_y{};
    float prev_jitter_x{}, prev_jitter_y{};
    std::uint32_t jittered[8]{};  // the first two rows of `cur` as the game uploads them (jitter applied), bit for bit
};
inline std::atomic<bool> jitter_ready{false};
inline Snapshot pending;
inline std::mutex lock;
inline std::uint64_t published{}, submitted{};

inline void Publish(Snapshot camera) {
    std::scoped_lock guard(lock);
    camera.seq = ++published;
    pending = camera;
}

inline Snapshot TakeForSubmit() {
    std::scoped_lock guard(lock);
    if (submitted == published) return {};
    submitted = published;
    return pending;
}
} // namespace Gow3::DlaaCapture
