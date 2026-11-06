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
    count
};

uint64_t get(Key);
void ext2_publication(bool begin); ///< Observe overlapping independent ext2 publication leases.
long control(tunix_sysctl_request&);
}
