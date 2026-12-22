// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::user {
struct CpuTimerClock;

/// One observer slot per scheduler accounting owner. The timer index owns the
/// source. Publishers may inspect armed without entering the timer lock.
struct CpuTimerWatch {
    CpuTimerClock* source = nullptr;
    bool armed = false;
};

void cpu_timer_execution(CpuTimerWatch&, bool running);

inline void observe_cpu_timer(CpuTimerWatch& watch, bool running) {
    if (__atomic_load_n(&watch.armed, __ATOMIC_ACQUIRE))
        cpu_timer_execution(watch, running);
}

void retire_cpu_timer_watch(CpuTimerWatch&);

/// Account for elapsed wall deadlines across a serialized UTC anchor step.
void recheck_realtime_timers(uint64_t generation, bool previous_valid, uint64_t previous,
                             uint64_t replacement);
}
