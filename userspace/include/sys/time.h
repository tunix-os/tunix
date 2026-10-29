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
#ifdef __cplusplus
}
#endif
