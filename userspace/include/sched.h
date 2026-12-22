// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>
#include <stdlib.h>
#include <string.h>
#include <tunix/scheduling.h>

#define SCHED_OTHER TU_SCHED_OTHER
#define SCHED_FIFO TU_SCHED_FIFO
#define SCHED_RR TU_SCHED_RR
struct sched_param { int sched_priority; };

#define CLONE_NEWNS TU_CLONE_NEWNS
#define CLONE_FS 0x200

/** Native fixed-size CPU set. This layout is not a Linux binary ABI. */
#define CPU_SETSIZE 64
typedef struct { uint64_t __bits; } cpu_set_t;

static inline void CPU_ZERO(cpu_set_t* set) { set->__bits = 0; }
static inline void CPU_SET(unsigned cpu, cpu_set_t* set) {
    if (cpu < CPU_SETSIZE) set->__bits |= UINT64_C(1) << cpu;
}
static inline void CPU_CLR(unsigned cpu, cpu_set_t* set) {
    if (cpu < CPU_SETSIZE) set->__bits &= ~(UINT64_C(1) << cpu);
}
static inline int CPU_ISSET(unsigned cpu, const cpu_set_t* set) {
    return cpu < CPU_SETSIZE && !!(set->__bits & (UINT64_C(1) << cpu));
}
static inline int CPU_COUNT(const cpu_set_t* set) { return __builtin_popcountll(set->__bits); }
static inline int CPU_EQUAL(const cpu_set_t* a, const cpu_set_t* b) {
    return a->__bits == b->__bits;
}
/** Dynamically sized masks are userspace bit arrays. Actual affinity requests
 * still enforce the native CPU ceiling; allocating a mask grants no authority. */
static inline size_t CPU_ALLOC_SIZE(size_t count) {
    return count > SIZE_MAX - 63 ? 0 : ((count + 63) / 64) * sizeof(uint64_t);
}
static inline cpu_set_t* CPU_ALLOC(size_t count) {
    const size_t bytes = CPU_ALLOC_SIZE(count);
    if (!bytes) { errno = EINVAL; return NULL; }
    return (cpu_set_t*)calloc(1, bytes);
}
static inline void CPU_FREE(cpu_set_t* set) { free(set); }
static inline void CPU_ZERO_S(size_t bytes, cpu_set_t* set) { memset(set, 0, bytes); }
static inline void CPU_SET_S(size_t cpu, size_t bytes, cpu_set_t* set) {
    if (cpu / 8 < bytes) ((unsigned char*)set)[cpu / 8] |= (unsigned char)(1u << (cpu % 8));
}
static inline void CPU_CLR_S(size_t cpu, size_t bytes, cpu_set_t* set) {
    if (cpu / 8 < bytes) ((unsigned char*)set)[cpu / 8] &= (unsigned char)~(1u << (cpu % 8));
}
static inline int CPU_ISSET_S(size_t cpu, size_t bytes, const cpu_set_t* set) {
    return cpu / 8 < bytes && (((const unsigned char*)set)[cpu / 8] & (1u << (cpu % 8)));
}
static inline int CPU_EQUAL_S(size_t bytes, const cpu_set_t* a, const cpu_set_t* b) {
    return !memcmp(a, b, bytes);
}
static inline int CPU_COUNT_S(size_t bytes, const cpu_set_t* set) {
    int count = 0;
    for (size_t i = 0; i < bytes; ++i)
        count += __builtin_popcount(((const unsigned char*)set)[i]);
    return count;
}
#ifdef __cplusplus
extern "C" {
#endif
int sched_get_priority_min(int);
int sched_get_priority_max(int);
int sched_getscheduler(pid_t);
int sched_setscheduler(pid_t, int, const struct sched_param*);
/// Pass nonzero for the default for new threads, or zero for the calling thread.
int tunix_sched_set_latency(enum tunix_latency_hint hint, int process_default);
/** Return the selected tunix_latency_hint, or -1 with errno set. */
int tunix_sched_get_latency(int process_default);
int sched_getparam(pid_t, struct sched_param*);
int sched_setparam(pid_t, const struct sched_param*);
int sched_rr_get_interval(pid_t, struct timespec*);
int unshare(int flags);
int setns(int descriptor, int type);
#ifdef __cplusplus
}
#endif
