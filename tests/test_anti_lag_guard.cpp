// SPDX-FileCopyrightText: Copyright 2026 bbport contributors
// SPDX-License-Identifier: GPL-2.0-or-later
// Standalone unit tests for the AMD Anti-Lag 2 consecutive-stall circuit breaker.
#include <cassert>
#include <cstdio>
#include "render/vk_low_latency.h"

using Vulkan::AntiLagStallGuard;

int main() {
    AntiLagStallGuard guard;
    assert(!guard.Tripped());

    // Below-threshold sleeps never trip.
    for (int i = 0; i < 10; ++i) {
        assert(!guard.ObserveSleepNs(AntiLagStallGuard::DefaultThresholdNs - 1));
    }
    assert(!guard.Tripped() && guard.consecutive == 0);

    // Non-consecutive stalls reset the streak cleanly.
    assert(!guard.ObserveSleepNs(AntiLagStallGuard::DefaultThresholdNs));
    assert(!guard.ObserveSleepNs(AntiLagStallGuard::DefaultThresholdNs + 50'000'000ull));
    assert(guard.consecutive == 2 && !guard.Tripped());
    assert(!guard.ObserveSleepNs(1'000'000ull));
    assert(guard.consecutive == 0 && !guard.Tripped());

    // ResetStreak clears partial streaks (e.g. when toggled off for FG) but never untrips.
    assert(!guard.ObserveSleepNs(AntiLagStallGuard::DefaultThresholdNs));
    assert(!guard.ObserveSleepNs(AntiLagStallGuard::DefaultThresholdNs));
    assert(guard.consecutive == 2 && !guard.Tripped());
    guard.ResetStreak();
    assert(guard.consecutive == 0 && !guard.Tripped());

    // Exactly DefaultMaxConsecutive (3) stalls in a row trip the guard permanently.
    assert(!guard.ObserveSleepNs(AntiLagStallGuard::DefaultThresholdNs));
    assert(!guard.ObserveSleepNs(AntiLagStallGuard::DefaultThresholdNs));
    assert(guard.ObserveSleepNs(AntiLagStallGuard::DefaultThresholdNs));
    assert(guard.Tripped());

    // Once tripped, ResetStreak and healthy frames cannot untrip the guard for the session.
    guard.ResetStreak();
    assert(guard.Tripped());
    assert(guard.ObserveSleepNs(0));
    assert(guard.Tripped());

    // Custom threshold/count edge case: max_consecutive == 1 trips immediately.
    AntiLagStallGuard strict{.threshold_ns = 50'000'000ull, .max_consecutive = 1};
    assert(!strict.ObserveSleepNs(49'999'999ull));
    assert(strict.ObserveSleepNs(50'000'000ull));
    assert(strict.Tripped());

    std::puts("Anti-Lag 2 stall guard: PASS (boundary, streak reset, trip, sticky state)");
    return 0;
}
