// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <fcntl.h>
#include <time.h>
#include <tunix/event_files.h>

#define TFD_CLOEXEC O_CLOEXEC
#define TFD_NONBLOCK O_NONBLOCK
#define TFD_TIMER_ABSTIME TU_TFD_ABSTIME
#define TFD_TIMER_CANCEL_ON_SET TU_TFD_CANCEL_ON_SET

#ifdef __cplusplus
extern "C" {
#endif

/// CLOCK_MONOTONIC or CLOCK_REALTIME. A successful read returns a uint64_t
/// count of expirations. Nonblocking reads fail with EAGAIN before expiry.
int timerfd_create(int clock, int flags);
/// Zero it_value disarms the timer. An absolute, cancelable realtime timer
/// reports ECANCELED on read after a discontinuous change to wall time.
int timerfd_settime(int fd, int flags, const struct itimerspec* value, struct itimerspec* previous);
/// Return a relative time remaining, including for an absolute timer.
int timerfd_gettime(int fd, struct itimerspec* value);

#ifdef __cplusplus
}
#endif
