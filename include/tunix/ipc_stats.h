// Copyright (c) 2026 Tunix contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <stdint.h>

/** Diagnostic builds only (SCHED_WAKE_PROFILE). TU_ARCH_PRCTL takes
 * TU_ARCH_IPC_STATS, the address of a tunix_ipc_stats, then a PID (0 for the calling
 * thread). Sampling another process's main thread requires machine admin.
 * Counters are per thread and individually sampled. They include unrelated
 * I/O on that thread. An uninstrumented kernel returns an error.
 */
#define TU_ARCH_IPC_STATS 0x5108
enum tunix_ipc_counter {
    TU_IPC_ENTRIES,  ///< All syscalls, including sampling.
    TU_IPC_WAITS,    ///< poll/select/epoll and native event waits, including zero timeout.
    TU_IPC_PARKS,    ///< Park attempts, including wake-before-switch races.
    TU_IPC_WAKES,    ///< Wake notifications followed by a dispatch.
    TU_IPC_IO,       ///< Scalar, vector and socket read/write syscalls, including EAGAIN.
    TU_IPC_BYTES,    ///< Positive return values of those I/O calls, in bytes.
    TU_IPC_BINDINGS, ///< Service binding control calls, including wakeups.
    TU_IPC_COUNTERS
};

struct tunix_ipc_stats {
    uint64_t value[TU_IPC_COUNTERS];
};
