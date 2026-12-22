// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

namespace kernel::thread {
struct Thread;

/**
 * Diagnostic wall-clock accounting, not host CPU residency or fair-policy debt.
 * Histogram bucket b is [2^b, 2^(b+1)) ns; bucket 0 includes zero and the final
 * bucket includes all larger values. Keep exact maxima alongside the buckets.
 */
struct RunStatistics {
    uint64_t last_notification_ns = 0, last_dispatch_ns = 0;
    uint64_t scheduled_ns = 0, dispatches = 0, preemptions = 0, migrations = 0, parks = 0;
    uint64_t runnable_ns = 0, runnable_max_ns = 0, runnable_samples = 0;
    uint64_t runnable_histogram[32]{};
    uint64_t wake_ns = 0, wake_max_ns = 0, wake_samples = 0;
    uint64_t cross_llc_migrations = 0, clock_regressions = 0;
    uint64_t bursts = 0, burst_total_ns = 0, burst_max_ns = 0;
};

struct QueueStatistics {
    uint64_t acquisitions = 0, contentions = 0, acquire_ns = 0, hold_ns = 0;
    uint64_t hold_max_ns = 0, hold_histogram[32]{};
};

struct SchedulerStatistics {
    QueueStatistics queue;
    uint64_t local_kicks = 0, remote_ipis = 0, coalesced_ipis = 0, received_ipis = 0;
    uint64_t steal_probes = 0, steals = 0, slice_expiries = 0;
    uint64_t assist_attempts = 0, assist_peers = 0, assist_threads = 0;
    uint64_t assist_pushes = 0, assist_cross_llc = 0, balance_expiries = 0;
    uint64_t shared_rebuilds = 0, shared_flows = 0, shared_hold_max_ns = 0;
    uint64_t timer_programs = 0, timer_reuses = 0;
    uint64_t timer_interrupts = 0, timer_handler_max_ns = 0;
    uint64_t policy_checks = 0, policy_preempts = 0, dispatch_preempts = 0, short_events = 0;
};

/**
 * PERF_TESTS only. A thread snapshot requires the current or a retired thread
 * and an owning lifetime reference. CPU snapshots use a bounded owner-CPU RPC;
 * callers hold no locks, and snapshots are not simultaneous across CPUs.
 */
bool run_statistics(Thread&, RunStatistics&);
bool scheduler_statistics(unsigned cpu, SchedulerStatistics&);
}
