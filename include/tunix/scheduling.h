#pragma once
#include <stdint.h>
#include <tunix/cpu_clock.h>

/** Scheduling operations. Mutations have no copyout. */
enum {
    TU_SCHED_GET = 0,
    TU_SCHED_SET = 1,
    TU_SCHED_SET_PRIORITY = 2,
    TU_SCHED_MIN = 3,
    TU_SCHED_MAX = 4,
    TU_SCHED_INTERVAL = 5, /**< Process query, returns nanoseconds. */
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
    /** Positive process targets use the leader's PID and zero all other fields. */
    struct tunix_clock_target target;
    struct tunix_sched_param parameters;
};
