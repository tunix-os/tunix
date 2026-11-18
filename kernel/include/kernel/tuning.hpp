#pragma once
#include <stdint.h>
#include <tunix/sysctl.h>

namespace kernel::tuning {
/** Stable settings consumed atomically at operation boundaries. Authority is
 * checked by the syscall adapter, not by the hot-path read helper. */
enum Key : unsigned {
    file_pages,
    readahead_pages,
    writeback_pages,
    dirty_percent,
    scheduler_protection,
    ext2_peak_publishers,
    ext2_reclaim_blocks,
    ext2_reservation_blocks,
    dirty_age_ms,
    read_inflight,
    cache_max_pages,
    cache_free_pages,
    cache_refaults,
    cache_evictions,
    cache_shard_hits,
    cache_descriptors,
    inode_cache_entries,
    dentry_cache_entries,
    metadata_reclaimed,
    parallel_reads,
    domain_profile,
    domain_wait_ns,
    domain_read_peak,
    write_inflight,
    dirty_background_percent,
    dirty_device_pages,
    dirty_pause_us,
    storage_profile,
    scratch_pages,
    scratch_hits,
    scratch_misses,
    scratch_backing,
    range_mapping,
    page_batch_pages,
    read_ahead_windows,
    write_ahead_windows,
    read_zero_full,
    io_completion_pages,
    fast_clock,
    image_maps,
    image_shared_faults,
    image_private_faults,
    image_cow_faults,
    image_reclaim_ptes,
    image_refaults,
    image_second_chances,
    image_reclaim_scans,
    image_fault_retries,
    image_reclaim,
    image_reclaim_age,
    reclaim_pages,
    compression_pool_bytes,
    compression_reclaim_pages,
    compression_pageouts,
    compression_restores,
    compression_pool_used,
    compression_enabled,
    compression_workers,
    compression_scan_pages,
    compression_age_ms,
    compression_min_saving,
    compression_budget_us,
    compression_reject_ms,
    compression_logical_bytes,
    compression_metadata_bytes,
    compression_encoded_bytes,
    compression_net_bytes,
    compression_capacity_rejects,
    compression_savings_rejects,
    compression_alloc_failures,
    compression_scans,
    compression_direct_attempts,
    compression_direct_progress,
    compression_worker_ns,
    compression_reserve_pages,
    compression_pageout_ns,
    compression_restore_ns,
    compression_restore_max_ns,
    compression_waits,
    compression_restore_failures,
    compression_worker_cpu_ns,
    physical_pages,
    free_pages,
    scheduler_request,
    scheduler_adaptive,
    scheduler_idle_wake,
    scheduler_smt,
    scheduler_smt_process,

    count
};

uint64_t get(Key);
/// Single boot caller, before userspace; publish RAM/topology-derived defaults.
void compression_defaults(uint64_t pool_bytes, unsigned workers);
void reclaimed_metadata();
void domain_wait(uint64_t ns);
void domain_reader(unsigned active);
void ext2_publication(bool begin); ///< Observe overlapping independent ext2 publication leases.
long control(tunix_sysctl_request&);
}
