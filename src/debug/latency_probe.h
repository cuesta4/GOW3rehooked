// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdlib>
#include <format>
#include <fstream>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>
#include "main/host.h"
#include "orbis/common/types.h"

// Input latency by stage (GOW3_LATENCY=1, any build): from the game reading the controller to the present of the frame that used
// it. The submit's number identifies the frame up to its flip, then the display buffer's address, as the game doesn't reuse
// one until its flip completes. Medians go to the log every 120 frames. PresentMon's MsUntilDisplayed adds the rest.
namespace Gow3::LatencyProbe {
inline const bool enabled = std::getenv("GOW3_LATENCY") != nullptr;
struct Sample { s64 input, submit, flip_submit, flip; size_t ahead; };
inline std::mutex mutex;
inline std::map<u64, Sample> submitted;   // by submit, not flipped yet
inline std::map<u64, Sample> flipping;    // by display buffer
inline std::vector<std::array<s64, 6>> done;
inline s64 last_input = 0;                // game main thread
inline u32 unmatched = 0;                 // flips of no known submit
inline std::vector<s64> displayed, costs; // present to display (present_wait), frame cost
inline u32 without_reserve = 0;           // of `costs`: frames started without a reserve frame

inline s64 Now() { return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count(); }
// _rehooked_/latency.csv: kind, time, value. Z the wait before the input, R Reflex slept in it (1: the frame loop waited too), S submit, F flip, A wait for the display and an image, P input to
// present (the third field, 1: locked), D present to display, C frame cost (1: without the reserve). Written by a short-lived thread.
struct Event { char kind; s64 at, value; bool flag; };
inline std::mutex trace_mutex;
inline std::vector<Event> trace;
inline void Trace(char kind, s64 value, bool flag = false) {
    if (!enabled) return;
    std::vector<Event> full;
    {
        std::scoped_lock lock(trace_mutex);
        trace.push_back({kind, Now(), value, flag});
        if (trace.size() >= 840) full.swap(trace), trace.reserve(900);
    }
    if (!full.empty()) std::thread([full = std::move(full)] {
        static std::mutex file_mutex;
        static bool started = false;
        std::scoped_lock lock(file_mutex);
        std::ofstream out(PortDirectory() / "latency.csv", std::exchange(started, true) ? std::ios::app : std::ios::trunc);
        for (const auto& e : full) out << e.kind << ',' << e.at << ',' << e.value << ',' << e.flag << '\n';
    }).detach();
}
inline void Input() { if (enabled) last_input = Now(); }
inline void Submit(u64 n) {
    if (!enabled) return;
    std::scoped_lock lock(mutex);
    submitted[n] = {last_input, Now()};
    Trace('S', 0);
}
inline void FlipSubmitted(u64 address, u64 n) {
    if (!enabled) return;
    std::scoped_lock lock(mutex);
    const auto it = submitted.find(n);
    if (it == submitted.end()) return void(++unmatched);
    auto& s = flipping[address] = it->second;
    s.ahead = size_t(submitted.rbegin()->first - n), s.flip_submit = Now();
    submitted.erase(submitted.begin(), std::next(it));
}
inline void Flipped(u64 address) {
    if (!enabled) return;
    std::scoped_lock lock(mutex);
    if (const auto it = flipping.find(address); it != flipping.end()) it->second.flip = Now(), Trace('F', 0);
}
inline void Displayed(s64 ns) {
    if (!enabled) return;
    std::scoped_lock lock(mutex);
    displayed.push_back(ns);
    Trace('D', ns);
}
inline void Cost(s64 ns, bool no_reserve) {
    if (!enabled) return;
    std::scoped_lock lock(mutex);
    costs.push_back(ns), without_reserve += no_reserve;
    Trace('C', ns, no_reserve);
}
inline void Presented(u64 address, bool reflex, bool locked) {
    if (!enabled) return;
    std::scoped_lock lock(mutex);
    const auto it = flipping.find(address);
    if (it == flipping.end() || !it->second.flip) return;  // a redraw
    const Sample s = it->second;
    const s64 now = Now();
    flipping.erase(it);
    Trace('P', now - s.input, locked);
    if (s.input) done.push_back({now - s.input, s.submit - s.input, s.flip_submit - s.submit, s.flip - s.flip_submit, now - s.flip, s64(s.ahead) * 1'000'000});
    if (done.size() < 120) return;
    static constexpr const char* names[]{"input to present", "game", "render", "flip wait", "present", "frames ahead"};
    std::string line = std::format("Latency (median/p95 ms; Reflex {}, locked {}, unmatched {}):", reflex, locked, unmatched);
    for (size_t i = 0; i < std::size(names); ++i) {
        std::ranges::sort(done, {}, [i](const auto& d) { return d[i]; });
        line += std::format(" {} {:.2f}/{:.2f}", names[i], done[done.size() / 2][i] * 1e-6, done[done.size() * 95 / 100][i] * 1e-6);
    }
    for (const auto& [name, v] : {std::pair{"present to display", &displayed}, {"frame cost", &costs}}) {
        if (v->empty()) continue;
        std::ranges::sort(*v);
        line += std::format(" {} {:.2f}/{:.2f}", name, (*v)[v->size() / 2] * 1e-6, (*v)[v->size() * 95 / 100] * 1e-6);
    }
    line += std::format(" without reserve {}/{}", without_reserve, costs.size());
    done.clear(), displayed.clear(), costs.clear(), unmatched = without_reserve = 0;
    Log(line);
}
} // namespace Gow3::LatencyProbe
