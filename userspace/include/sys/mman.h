#pragma once
#include <tunix.h>
/* Also expose the anonymous mapping flags to configure-time feature probes. */
#define MAP_ANONYMOUS TU_MAP_ANONYMOUS
#define MAP_ANON MAP_ANONYMOUS

#ifdef __cplusplus
extern "C" {
#endif
int shm_open(const char*, int flags, mode_t);
int shm_unlink(const char*);
#ifdef __cplusplus
}
#endif
