#pragma once
#include <tunix.h>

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
#ifdef __cplusplus
extern "C" {
#endif
int unshare(int flags);
int setns(int descriptor, int type);
#ifdef __cplusplus
}
#endif
