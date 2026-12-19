// SPDX-License-Identifier: GPL-2.0-or-later

#include <algorithm>
#include <bit>
#include <cstdlib>

#include "present/display_pacer.h"

namespace Vulkan {

namespace {

/// Two display times more than this apart do not tell anything about the grid.
constexpr s64 MaxIntervalNs = 250'000'000;
/// A display time this close to the grid of refreshes lies on it.
constexpr s64 CoherenceToleranceNs = 300'000;
/// The refined refresh period stays this close to the reported one, in parts per thousand.
constexpr s64 MaxPeriodDeviationPermille = 10;
constexpr s64 PeriodFilter = 32;
/// A finished frame that waits this long for the display was held back by its cadence. A
/// display that follows the frames takes them within a fraction of this.
constexpr s64 HeldSlackNs = 1'000'000;
/// Time a frame should be ready before the display takes it.
constexpr s64 MarginNs = 2'500'000;
constexpr s64 MinTargetNs = 2'000'000;
/// A frame that finished after its target missed its scanout; the target backs off.
constexpr s64 MissBoostStepNs = 500'000;
constexpr s64 MaxMissBoostNs = 3'000'000;
constexpr s64 MissBoostDecayNs = 1'000;
constexpr s64 MaxSlewNs = 500'000;
constexpr s64 DeadbandNs = 50'000;
/// Draining a frame queued in the display, outside the budget of the usual corrections.
constexpr s64 DrainSlewNs = 250'000;
constexpr u64 HistoryMask = (u64{1} << 32) - 1;
/// The guest vblank can only lock to a display whose period is within this many parts per
/// thousand of a multiple or a divisor of its own.
constexpr s64 MaxRatioErrorPermille = 6;
constexpr s64 MaxRatio = 4;

/// Weight of each latch in the smoothed vblank grid of the VRR pacer.
constexpr s64 VrrGridFilter = 16;
/// Time between the 95th percentile of the production times and the present.
constexpr s64 VrrMarginNs = 1'000'000;
constexpr u32 VrrMinSamples = 16;
/// More latches off that cadence than this among the last 32: the frames flip as submitted at the game's own pace (flip rate
/// 0, a game slower than the vblank), with no grid to even out; each goes out as soon as it is ready.
constexpr int VrrMaxOffCadence = 4;

} // Anonymous namespace

DisplayPacer::DisplayPacer(const s64 vblank_period_ns_) : vblank_period_ns{vblank_period_ns_} {}

void DisplayPacer::SetNominalDisplayPeriod(const s64 period_ns) {
    // The reported rate may be rounded differently between queries of the same mode.
    const s64 difference = std::abs(period_ns - nominal_display_period_ns);
    if (period_ns == nominal_display_period_ns ||
        (period_ns != 0 && nominal_display_period_ns != 0 &&
         difference * 1000 <= nominal_display_period_ns * 5)) {
        return;
    }
    nominal_display_period_ns = period_ns;
    Reset();
}

void DisplayPacer::Reset() {
    display_period_ns = nominal_display_period_ns;
    last_display_ns = 0;
    count = 0;
    index = 0;
    coherent_history = 0;
    held_history = 0;
    history_count = 0;
    locked = false;
    target_ns = 0;
    miss_boost_ns = 0;
    budget_ns = 0;
}

s64 DisplayPacer::ProductionPercentile95() const {
    if (count == 0) {
        return 0;
    }
    std::array<s64, Window> sorted;
    std::copy_n(production.begin(), count, sorted.begin());
    const u32 k = (count * 95) / 100;
    std::nth_element(sorted.begin(), sorted.begin() + k, sorted.begin() + count);
    return sorted[k];
}

bool DisplayPacer::IsCommensurate() const {
    if (display_period_ns <= 0 || vblank_period_ns <= 0) {
        return false;
    }
    const s64 longer = std::max(display_period_ns, vblank_period_ns);
    const s64 shorter = std::min(display_period_ns, vblank_period_ns);
    const s64 ratio = (longer + shorter / 2) / shorter;
    return ratio >= 1 && ratio <= MaxRatio &&
           std::abs(longer - ratio * shorter) * 1000 <= longer * MaxRatioErrorPermille;
}

DisplayPacer::Stats DisplayPacer::TakeStats() {
    const Stats stats{
        .samples = stat_samples,
        .coherent = static_cast<u32>(std::popcount(coherent_history)),
        .held = static_cast<u32>(std::popcount(held_history)),
        .history = history_count,
        .production_p95_ns = ProductionPercentile95(),
        .corrections_ns = stat_corrections_ns,
    };
    stat_samples = 0;
    stat_corrections_ns = 0;
    return stats;
}

DisplayPacer::Result DisplayPacer::AddSample(const s64 latch_ns, const s64 ready_ns,
                                             const s64 submitted_ns, const s64 display_ns, const bool reserve) {
    ++stat_samples;
    const s64 frame_production = std::max<s64>(ready_ns - latch_ns, 0);
    const s64 frame_slack = std::max<s64>(display_ns - submitted_ns, 0);
    const s64 latency = display_ns - latch_ns;
    production[index] = frame_production;
    index = (index + 1) % Window;
    count = std::min(count + 1, Window);

    // A display with a cadence of its own takes frames on a grid of refreshes, whatever the
    // frames do. One that follows the frames takes them at arbitrary times.
    bool coherent = false;
    if (display_period_ns > 0 && last_display_ns != 0) {
        const s64 interval = display_ns - last_display_ns;
        if (interval > 0 && interval < MaxIntervalNs) {
            const s64 refreshes = (interval + display_period_ns / 2) / display_period_ns;
            const s64 residual = interval - refreshes * display_period_ns;
            coherent = refreshes >= 1 && std::abs(residual) <=
                                             std::max(CoherenceToleranceNs, display_period_ns / 25);
            if (coherent) {
                display_period_ns += (interval / refreshes - display_period_ns) / PeriodFilter;
                const s64 deviation =
                    nominal_display_period_ns * MaxPeriodDeviationPermille / 1000;
                display_period_ns =
                    std::clamp(display_period_ns, nominal_display_period_ns - deviation,
                               nominal_display_period_ns + deviation);
            }
        }
    }
    last_display_ns = display_ns;

    const bool held = frame_slack > HeldSlackNs;
    coherent_history = ((coherent_history << 1) | (coherent ? 1U : 0U)) & HistoryMask;
    held_history = ((held_history << 1) | (held ? 1U : 0U)) & HistoryMask;
    history_count = std::min(history_count + 1, History);
    const u32 coherent_count = static_cast<u32>(std::popcount(coherent_history));
    const u32 held_count = static_cast<u32>(std::popcount(held_history));

    // The guest vblank may drift from nominal by at most 0.5% on average, plus one initial
    // half-period phase move.
    const s64 budget_cap = vblank_period_ns / 2 + 1'000'000;
    const bool commensurate = IsCommensurate();
    if (!locked) {
        if (commensurate && history_count >= History / 2 &&
            coherent_count * 4 >= history_count * 3 && held_count * 3 >= history_count) {
            locked = true;
            budget_ns = budget_cap;
        }
    } else if (!commensurate ||
               (history_count >= History && (coherent_count < History / 2 || held_count < 4))) {
        locked = false;
    }
    budget_ns = std::min(budget_ns + vblank_period_ns / 200, budget_cap);
    if (!locked) {
        target_ns = 0;
        miss_boost_ns = 0;
        return {.locked = false, .correction_ns = 0};
    }

    if (target_ns != 0 && frame_production > target_ns) {
        miss_boost_ns = std::min(miss_boost_ns + MissBoostStepNs, MaxMissBoostNs);
    } else {
        miss_boost_ns = std::max<s64>(miss_boost_ns - MissBoostDecayNs, 0);
    }
    const bool one_to_one = display_period_ns * 4 >= vblank_period_ns * 3 && display_period_ns * 3 <= vblank_period_ns * 4;
    // The present fence covers only the final pass. When the next render consistently overlaps it,
    // keep the full safety margin instead of decaying it after each fast pass.
    const s64 boost = reserve && one_to_one ? MaxMissBoostNs : miss_boost_ns;
    const s64 production_ns = ProductionPercentile95();
    const s64 max_target = display_period_ns * 9 / 10;
    target_ns = std::clamp(production_ns + MarginNs + boost, std::min(MinTargetNs, max_target), max_target);
    if (production_ns + MarginNs + miss_boost_ns > max_target) {
        // The GPU cannot finish frames within a refresh, so the phase makes no difference.
        return {.locked = true, .correction_ns = 0};
    }

    // With refreshes to spare, only the phase within the shorter period is steered: the display's queue drains by itself.
    const s64 phase_period = std::min(display_period_ns, vblank_period_ns);
    s64 error = latency - target_ns;
    if (one_to_one) {
        // One frame a refresh: an earlier vblank only lengthens the display's queue, so the phase moves later, past the whole
        // refresh a late frame left queued. The display shows the queued frames meanwhile.
        // Gently, as a correction takes some ten frames to show in the display times: past the target, frames miss a refresh.
        if (error > DeadbandNs) {
            const s64 drain = std::min(error / 32, DrainSlewNs);
            stat_corrections_ns += drain;
            return {.locked = true, .correction_ns = drain};
        }
    } else {
        error %= phase_period;
        if (error > phase_period / 2) {
            error -= phase_period;
        } else if (error < -phase_period / 2) {
            error += phase_period;
        }
    }
    if (std::abs(error) < DeadbandNs) {
        return {.locked = true, .correction_ns = 0};
    }
    s64 correction = std::clamp(error / 8, -MaxSlewNs, MaxSlewNs);
    correction = std::clamp(correction, -budget_ns, budget_ns);
    budget_ns -= std::abs(correction);
    stat_corrections_ns += correction;
    return {.locked = true, .correction_ns = correction};
}

VrrPacer::VrrPacer(const s64 vblank_period_ns_) : vblank_period_ns{vblank_period_ns_} {}

void VrrPacer::Reset() {
    grid_ns = 0;
    submitted_ns = 0;
    count = 0;
    index = 0;
    last_latch_ns = 0;
    off_cadence = 0;
}

s64 VrrPacer::Plan(const s64 latch_ns, const bool variable) {
    if (last_latch_ns && (latch_ns <= last_latch_ns || latch_ns - last_latch_ns > MaxIntervalNs)) Reset();
    if (last_latch_ns) {
        const s64 gap = latch_ns - last_latch_ns;
        const s64 ticks = (gap + vblank_period_ns / 2) / vblank_period_ns;
        const s64 tolerance = std::max<s64>(500'000, vblank_period_ns / 8);
        off_cadence = (off_cadence << 1) | u32(!ticks || std::abs(gap - ticks * vblank_period_ns) > tolerance);
        const s64 predicted = grid_ns + ticks * vblank_period_ns;
        const s64 error = latch_ns - predicted;
        grid_ns = ticks && std::abs(error) < vblank_period_ns / 4 ? predicted + error / VrrGridFilter : latch_ns;
    } else {
        grid_ns = latch_ns;
    }
    last_latch_ns = latch_ns;
    if (!variable && std::popcount(off_cadence) > VrrMaxOffCadence) return 0;
    return grid_ns + vblank_period_ns * 9 / 10;
}

s64 VrrPacer::Ready(const s64 ready_ns) {
    const s64 limit = vblank_period_ns * 9 / 10;
    // A timeout or a late wakeup must not poison the next 64 frames.
    if (ready_ns >= grid_ns + limit) return 0;
    production[index] = std::max<s64>(0, ready_ns - grid_ns);
    index = (index + 1) % Window;
    count = std::min(count + 1, Window);
    if (!submitted_ns || count < VrrMinSamples) return 0;

    std::array<s64, Window> sorted;
    std::copy_n(production.begin(), count, sorted.begin());
    const u32 k = count * 95 / 100;
    std::nth_element(sorted.begin(), sorted.begin() + k, sorted.begin() + count);
    const s64 target = grid_ns + std::min(limit, sorted[k] + VrrMarginNs);
    const s64 next = submitted_ns + vblank_period_ns;
    const s64 step = vblank_period_ns / 64;
    return std::min(grid_ns + limit, std::clamp(target, next - step, next + step));
}

} // namespace Vulkan
