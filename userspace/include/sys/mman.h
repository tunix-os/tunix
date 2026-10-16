#pragma once
#include <tunix.h>

#ifdef __cplusplus
extern "C" {
#endif
int shm_open(const char*, int flags, mode_t);
int shm_unlink(const char*);
#ifdef __cplusplus
}
#endif
