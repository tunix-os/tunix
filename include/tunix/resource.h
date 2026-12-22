// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

#define TU_RLIM_INFINITY UINT64_MAX

// NPROC counts creation-UID tasks, including reserved/retiring tasks. The other
// resources numbered 64+ are Tunix extensions, not POSIX resource numbers or RSS limits.
enum tunix_resource {
    TU_RLIMIT_CPU = 0, ///< Aggregate user and kernel CPU time, in seconds.
    TU_RLIMIT_FSIZE = 1, ///< Maximum write boundary and file growth, in bytes.
    TU_RLIMIT_STACK = 3, // Main-stack growth limit, bytes; not a resident-RAM reservation.
    TU_RLIMIT_NPROC = 6,
    TU_RLIMIT_NOFILE = 7,
    TU_RLIMIT_MEMLOCK = 8,
    TU_RLIMIT_SIGPENDING = 11,
    TU_RLIMIT_MSGQUEUE = 12, ///< POSIX queue reservation bytes charged to the real UID.
    TU_RLIMIT_NICE = 13, ///< Soft floor for priority raises, encoded as 20 minus nice.
    TU_RLIMIT_THREADS = 64,
    TU_RLIMIT_TASK_BYTES = 65,
    TU_RLIMIT_UID_TASK_BYTES = 66
};

struct tunix_rlimit {
    uint64_t current, maximum;
};

struct tunix_task_usage {
    uint32_t version, bytes;
    uint64_t threads_reserved, threads_live, threads_retiring, owners;
    uint64_t charged_bytes, peak_charged_bytes, metadata_bytes, user_shadow_bytes, denied;
    uint64_t process_tasks, process_bytes, process_peak_tasks, process_peak_bytes, process_denied;
    uint64_t uid_tasks, uid_bytes, uid_processes, uid_peak_tasks, uid_peak_bytes, uid_denied;
    uint64_t managed_reserved_pages, managed_backing_pages, managed_metadata_pages;
    uint64_t cleanup_queued, cleanup_waiting, physical_free_pages;
    uint64_t cached_frame_pages, shadow_split_pages;
    uint64_t queue_acquisitions, queue_wait_ns, queue_hold_ns, queue_hold_max_ns;
    uint64_t queue_hold_histogram[32];
    uint64_t timer_interrupts, timer_handler_max_ns, remote_ipis;
    uint32_t real_uid, diagnostic;
};
