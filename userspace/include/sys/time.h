#pragma once
#include <tunix.h>

typedef long suseconds_t;

struct timeval {
    time_t tv_sec;
    suseconds_t tv_usec;
};

#ifdef __cplusplus
extern "C" {
#endif
int utimes(const char*, const struct timeval[2]);
/** UTC wall time via clock_gettime; the obsolete timezone argument must be NULL. */
int gettimeofday(struct timeval*, void*);
#ifdef __cplusplus
}
#endif
