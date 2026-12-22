// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/compression.hpp>
#include <kernel/owned_pages.hpp>

namespace kernel::vm::pager {
/// Initializes resident fault workspaces; idempotent, sleepable, no VM/backend locks.
bool initialize();
/// Start the unified cache/anonymous pressure controller before user launch.
bool start();
/** Bounded anonymous-only direct reclaim. No VM/backend locks, no filesystem
 * recursion; false means no proven allocator progress, not data loss. */
bool recover();
/// Try local anonymous reclaim before refusing an application fault. Does
/// not recurse into filesystem I/O. Same caller context as recover().
void recover_workload(user::workload::Controller*, size_t bytes = 4096);
/// Preserve allocator headroom before an outer fault fill/restore; no VM/backend locks.
void prepare_allocation();
/** Coalesced restoration. Caller retains the logical page through this operation.
 * No VM/backend locks; allocation/decode failure preserves compressed contents. */
bool restore(user::owned::Page&);

/** Non-atomic observational sample. Logical aliases and physical pool use have
 * separate counters; these transitions alone do not measure net RAM savings. */
struct Stats {
    uint64_t restores;        ///< Completed decodes; coalesced readers do not add a decode.
    uint64_t waits;           ///< Descriptor-phase wait attempts, including spurious hash wakeups.
    uint64_t failures;        ///< Frame/decode failures after workspace admission.
    uint64_t pageouts;        ///< Completed physical-frame withdrawals into encoded backing.
    uint64_t scans;           ///< Scan budget consumed, including ineligible/empty index steps.
    uint64_t direct_attempts; ///< Admitted direct-reclaim operations.
    /// Calls observing increased free frames; concurrent frees can contribute.
    uint64_t direct_progress;
    uint64_t worker_ns;      ///< Compression/compaction wall time, including preemption/waits.
    uint64_t reserve_pages;  ///< Available raw emergency frames, up to the online CPU count.
    uint64_t pageout_ns;     ///< Cumulative successful pageout wall time.
    uint64_t restore_ns;     ///< Cumulative restore wall time, including frame acquisition.
    uint64_t restore_max_ns; ///< Maximum of those restore intervals, not pure codec latency.
    uint64_t worker_cpu_ns;  ///< Sampled worker CPU time, excluding IRQ and descheduled time.
};

Stats stats();
void record_pageout(uint64_t elapsed);
/// Root diagnostic sweep; budget counts scanned resident descriptors, including skips.
unsigned reclaim(unsigned maximum, bool age = false);
#if TUNIX_SELF_TESTS
void test_restore_hook(void (*)(void*), void*);
void test_allocations(size_t);
#endif
}
