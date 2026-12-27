// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <sys/types.h>

struct timeval {
    time_t tv_sec;
    suseconds_t tv_usec;
};

#define timerisset(tv) ((tv)->tv_sec != 0 || (tv)->tv_usec != 0)
#define timerclear(tv) ((void)((tv)->tv_sec = (tv)->tv_usec = 0))

/** Compare normalized timevals with a relational or equality operator. */
#define timercmp(a, b, op) \
    (((a)->tv_sec == (b)->tv_sec) ? ((a)->tv_usec op (b)->tv_usec) : \
                                  ((a)->tv_sec op (b)->tv_sec))

#define ITIMER_REAL 0
#define ITIMER_VIRTUAL 1
#define ITIMER_PROF 2

/** One process timer shared by threads and alarm(). REAL is implemented;
 * CPU-time timers return ENOTSUP. Values are relative seconds/microseconds.
 * Exec retains the timer; fork children start disarmed. NULL new_value fails.
 * Failed old-value copyout leaves the timer unchanged. */
struct itimerval {
    struct timeval it_interval, it_value;
};

#ifdef __cplusplus
extern "C" {
#endif
int utimes(const char*, const struct timeval[2]);
/** UTC wall time via clock_gettime; the obsolete timezone argument must be NULL. */
int gettimeofday(struct timeval*, void*);
int setitimer(int, const struct itimerval*, struct itimerval*);
int getitimer(int, struct itimerval*);
#ifdef __cplusplus
}
#endif
