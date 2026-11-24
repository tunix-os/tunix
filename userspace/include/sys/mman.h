#pragma once
#include <tunix.h>
/* Also expose the anonymous mapping flags to configure-time feature probes. */
#define MAP_ANONYMOUS TU_MAP_ANONYMOUS
#define MAP_ANON MAP_ANONYMOUS
#define POSIX_MADV_NORMAL TU_FADV_NORMAL
#define POSIX_MADV_RANDOM TU_FADV_RANDOM
#define POSIX_MADV_SEQUENTIAL TU_FADV_SEQUENTIAL
#define POSIX_MADV_WILLNEED TU_FADV_WILLNEED
#define POSIX_MADV_DONTNEED TU_FADV_DONTNEED
#define MCL_CURRENT TU_MCL_CURRENT
#define MCL_FUTURE TU_MCL_FUTURE

#ifdef __cplusplus
extern "C" {
#endif
int shm_open(const char*, int flags, mode_t);
int shm_unlink(const char*);
int posix_madvise(void*, size_t, int);
int mlock(const void*, size_t);
int munlock(const void*, size_t);
int mlockall(int);
int munlockall(void);
#ifdef __cplusplus
}
#endif
