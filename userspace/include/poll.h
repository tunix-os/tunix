// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>
#include <tunix/socket_options.h>
#ifdef __cplusplus
extern "C" {
#endif
typedef unsigned long nfds_t;

struct pollfd {
    int fd;
    short events, revents;
};

enum {
    POLLIN = TU_POLLIN,
    POLLPRI = TU_POLLPRI,
    POLLOUT = TU_POLLOUT,
    POLLERR = TU_POLLERR,
    POLLHUP = TU_POLLHUP,
    POLLNVAL = TU_POLLNVAL,
    POLLRDHUP = TU_POLLRDHUP
};

int poll(struct pollfd*, nfds_t, int);
/** Atomically wait with an optional temporary signal mask; timeout is unchanged. */
int ppoll(struct pollfd*, nfds_t, const struct timespec*, const sigset_t*);
#ifdef __cplusplus
}
#endif
