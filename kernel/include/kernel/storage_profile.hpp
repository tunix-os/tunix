// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <kernel/tuning.hpp>

namespace kernel::storage_profile {
/** Diagnostic scopes use current-thread CPU accounting, including across waits
 * and migration. Child scopes are subtracted from exclusive time. Never use in
 * IRQ/NMI, or interpret overlapping wall time on different threads as additive.
 * Scope ownership is thread-local; updates are sharded by completion CPU.
 * Runtime bank zero disables collection. No allocation or remote sampling. */
enum class Phase : unsigned {
    user_copy,
    ext2_write,
    ext2_prepare,
    ext2_mutate,
    ext2_promote, ///< Retained diagnostic slot for historical profiles.
    ext2_read,
    file_fill,
    file_copy,
    file_promote,
    cache_acquire,
    cache_store,
    cache_flush,
    cache_read,
    block_read,
    block_write,
    nvme_submit,
    nvme_copy,
    nvme_complete,
    nvme_publish,
    nvme_lock,
    nvme_queue,
    nvme_hardware,
    ahci_copy,
    page_alloc,
    file_retire,
    ext2_group,       ///< Wait for an allocation group lease.
    ext2_publication, ///< Wait for publication and dirty throttling.
    ext2_sync,
    ahci_worker,
    page_free,
    vm_shootdown,
    ext2_scratch,
    ext2_scratch_free,
    ext2_map,
    ext2_validate,
    ext2_stage,
    ext2_commit,
    file_reserve,
    file_retire_page,
    ext2_file_prepare,
    file_read_prepare,   ///< Detached admission and canonical reservation CPU.
    file_write_prepare,  ///< Snapshot and asynchronous write submission CPU.
    file_write_complete, ///< Completion collection and version publication CPU.
    jbd2_full,           ///< Descriptor log, commit, checkpoint and head advance.
    jbd2_fast,           ///< Ordered data drain and sealed fast-commit record.
    jbd2_checkpoint,     ///< Stable transaction to home and head advance.
    jbd2_fence,          ///< Media flush, excluding the ordered dirty-file drain.
    file_lifecycle,      ///< Wait to exclude mount-wide operations from this write.
    file_domain_wait,    ///< Contended page-domain admission, across all operations.
    file_prefill,        ///< Copy into unpublished cache frames under inode admission.
    file_submit,         ///< Detached writeback copy and device submission.
    file_read_fault,     ///< Fault on mapped file data or instructions.
    file_write_fault,    ///< Fault on mapped file output, including upgrades.
    user_direct,         ///< Completed no-fault user/cache copies, excluding admission.
    // Namespace costs, including staged mutations and final orphan release.
    vfs_open,
    vfs_close,
    vfs_rename,
    vfs_unlink,
    ext2_lookup,
    ext2_create,
    ext2_rename,
    ext2_unlink,
    ext2_ialloc,
    ext2_insert,
    ext2_store,
    ext2_drop,
    ext2_probe,
    count
};
constexpr unsigned banks = 9, phases = unsigned(Phase::count);

/** Completed scope/event counters. Inclusive rows overlap their descendants. */
struct Row {
    uint64_t calls, bytes;    ///< Completed observations and caller-specified payload bytes.
    uint64_t wall_ns, cpu_ns; ///< Elapsed and scheduled user+kernel time; events have zero CPU.
    uint64_t exclusive_wall_ns, exclusive_cpu_ns; ///< Nested scope time subtracted.
    uint64_t maximum_wall_ns, maximum_cpu_ns;
    uint64_t histogram[16]; ///< log2 microseconds; final bucket includes overflow.
};

struct QueueRow {
    uint64_t submissions, bytes, depth_sum, depth_peak;
    uint64_t depth_histogram[16]; ///< Occupancy sampled at submission, not time-weighted.
};

struct Data {
    uint64_t magic = 0x545553544f523137, version = 2, cpu_count = 0;
    uint64_t bank_count = banks, phase_count = phases, row_bytes = sizeof(Row);
    uint64_t invalid = 0, queue_row_bytes = sizeof(QueueRow);
    uint64_t root = 0; ///< Kernel CR3 for the stopped-guest fixture's virtual reads.
    Row (*rows)[banks][phases] = nullptr;
    QueueRow (*queues)[banks][4] = nullptr;
};

/// First nonzero bank selection, serialized by the sysctl writer. Backing remains
/// available after disable so in-flight scopes can finish and tools can sample.
bool prepare();
extern Data data; ///< Read only with CPUs stopped; private debug-fixture layout.
unsigned bank();  ///< Zero disables profiling; nonzero selects the global collection bank.
/// Observe SQ occupancy after publication; queue indices aggregate controllers.
void submission(unsigned bank, unsigned queue, unsigned depth, uint64_t bytes);
/// Record asynchronous elapsed latency without inventing a CPU-time attribution.
void event(Phase, unsigned bank, uint64_t bytes, uint64_t wall);

/** Current-thread diagnostic span, safe across blocking/migration. Disabled
 * spans only retain a zero bank. No scope may outlive its thread or be moved to
 * another thread. See docs/storage-benchmark.md for interpretation and limits. */
class Scope {
    Phase phase_;
    unsigned bank_;
    uint64_t bytes_, wall_, cpu_, child_wall_, child_cpu_;
    void** context_;
    Scope* parent_;
    void start(Phase, uint64_t);

public:
    Scope(Phase phase, uint64_t bytes = 0) : bank_(0) {
        if (tuning::get(tuning::storage_profile))
            start(phase, bytes);
    }

    ~Scope();
    Scope(const Scope&) = delete;
    Scope& operator=(const Scope&) = delete;
};
}
