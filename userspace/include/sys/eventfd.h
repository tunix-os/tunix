// Copyright (c) 2026 Tunix contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once
#include <fcntl.h>
#include <stdint.h>
#include <tunix/eventfd.h>

#define EFD_SEMAPHORE TU_EFD_SEMAPHORE
#define EFD_CLOEXEC O_CLOEXEC
#define EFD_NONBLOCK O_NONBLOCK

typedef uint64_t eventfd_t;

#ifdef __cplusplus
extern "C" {
#endif

/** Open a pollable counter. Reads drain the accumulated count or take one
 * unit with EFD_SEMAPHORE. Writes add up to UINT64_MAX - 1. At the empty or
 * full boundary EFD_NONBLOCK returns EAGAIN instead of sleeping. */
int eventfd(unsigned int initial, int flags);
/// Read one native 64-bit value. Return 0 on success or -1 with errno set.
int eventfd_read(int fd, eventfd_t* value);
/// Add a native 64-bit value. UINT64_MAX is reserved and fails with EINVAL.
int eventfd_write(int fd, eventfd_t value);

#ifdef __cplusplus
}
#endif
