// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>
#include <sys/time.h>

#define FD_SETSIZE TU_FDSET_MAX
typedef uint64_t fd_mask;

typedef struct {
    uint64_t __bits[FD_SETSIZE / 64];
} fd_set;

static inline void __tunix_fd_zero(fd_set* set) {
    for (unsigned i = 0; i < FD_SETSIZE / 64; ++i)
        set->__bits[i] = 0;
}

static inline void __tunix_fd_set(int fd, fd_set* set) {
    set->__bits[(unsigned)fd / 64] |= (uint64_t)1 << ((unsigned)fd % 64);
}

static inline void __tunix_fd_clr(int fd, fd_set* set) {
    set->__bits[(unsigned)fd / 64] &= ~((uint64_t)1 << ((unsigned)fd % 64));
}

static inline int __tunix_fd_isset(int fd, const fd_set* set) {
    return !!(set->__bits[(unsigned)fd / 64] & ((uint64_t)1 << ((unsigned)fd % 64)));
}

// Evaluate each argument once while exposing the standard macro names.
#define FD_ZERO(set) __tunix_fd_zero((set))
#define FD_SET(fd, set) __tunix_fd_set((fd), (set))
#define FD_CLR(fd, set) __tunix_fd_clr((fd), (set))
#define FD_ISSET(fd, set) __tunix_fd_isset((fd), (set))

#ifdef __cplusplus
extern "C" {
#endif
int select(int, fd_set*, fd_set*, fd_set*, struct timeval*);
int pselect(int, fd_set*, fd_set*, fd_set*, const struct timespec*, const sigset_t*);
#ifdef __cplusplus
}
#endif
