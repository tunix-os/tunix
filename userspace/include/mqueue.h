// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>
#include <signal.h>
typedef int mqd_t;

struct mq_attr {
    long mq_flags, mq_maxmsg, mq_msgsize, mq_curmsgs;
};

#define MQ_PRIO_MAX 32768
#ifdef __cplusplus
extern "C" {
#endif
mqd_t mq_open(const char*, int, ...);
int mq_close(mqd_t);
int mq_unlink(const char*);
int mq_send(mqd_t, const char*, size_t, unsigned);
ssize_t mq_receive(mqd_t, char*, size_t, unsigned*);
int mq_getattr(mqd_t, struct mq_attr*);
int mq_setattr(mqd_t, const struct mq_attr*, struct mq_attr*);
int mq_notify(mqd_t, const struct sigevent*);
int mq_timedsend(mqd_t, const char*, size_t, unsigned, const struct timespec*);
ssize_t mq_timedreceive(mqd_t, char*, size_t, unsigned*, const struct timespec*);
/* Tunix extensions accept either monotonic or realtime absolute deadlines. */
int mq_clocksend(mqd_t, const char*, size_t, unsigned, clockid_t, const struct timespec*);
ssize_t mq_clockreceive(mqd_t, char*, size_t, unsigned*, clockid_t, const struct timespec*);
#ifdef __cplusplus
}
#endif
