// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <tunix/cpu_clock.h>

/**
 * Native process niceness entry point. The first four arguments are an
 * operation, selector type, ID and signed nice value or relative adjustment.
 * GET and ADJUST encode success as 20 minus niceness. SET returns zero.
 * Unused arguments must be zero. Errors use the ordinary negative errno ABI.
 */
enum { TU_FAIR_PRIORITY = 588 };

/** Scheduling operations. Mutations have no copyout. */
enum {
    TU_SCHED_GET = 0,
    TU_SCHED_SET = 1,
    TU_SCHED_SET_PRIORITY = 2,
    TU_SCHED_MIN = 3,
    TU_SCHED_MAX = 4,
    TU_SCHED_INTERVAL = 5, /**< Process query, returns nanoseconds. */
    TU_SCHED_GET_LATENCY = 6, /**< Return the hint in parameters.policy. */
    TU_SCHED_SET_LATENCY = 7, /**< Set parameters.policy; parameters.priority must be zero. */
    TU_SCHED_PROCESS = 0x100, /**< Use PID alone, or zero for the calling task. */
};

enum {
    TU_SCHED_OTHER = 0,
    TU_SCHED_FIFO = 1,
    TU_SCHED_RR = 2,
    TU_SCHED_RT_MIN = 1,
    TU_SCHED_RT_MAX = 99,
};

struct tunix_sched_param {
    int32_t policy, priority;
};

struct tunix_thread_schedule {
    /**
     * Positive POSIX process targets use the leader's PID with other fields
     * zero. For latency operations, a zero target selects the calling thread,
     * or its process's new-thread default with TU_SCHED_PROCESS set.
     */
    struct tunix_clock_target target;
    struct tunix_sched_param parameters;
};

/** Latency hints change future fair requests without changing CPU weight. */
enum tunix_latency_hint {
    TU_LATENCY_AUTO,        /**< Follow the system automatic renewal policy. */
    TU_LATENCY_INTERACTIVE, /**< Allow short renewals after a qualifying sleep. */
    TU_LATENCY_BATCH,       /**< Renew at the normal configured request length. */
};

/** Select a process, process group, or real UID. A zero selector means self. */
enum tunix_priority_target {
    TU_PRIO_PROCESS,
    TU_PRIO_PGRP,
    TU_PRIO_USER,
};

enum tunix_priority_operation {
    TU_PRIO_GET,
    TU_PRIO_SET,
    TU_PRIO_ADJUST, ///< Atomic signed relative adjustment of the calling process.
};
