// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>
#include <pthread.h>

#define SS_ONSTACK TU_SS_ONSTACK
#define SS_DISABLE TU_SS_DISABLE
#define MINSIGSTKSZ TU_MINSIGSTKSZ
#define SIGSTKSZ 8192
#define CLD_EXITED TU_CLD_EXITED
#define CLD_KILLED TU_CLD_KILLED
#define CLD_DUMPED TU_CLD_DUMPED
#define CLD_TRAPPED TU_CLD_TRAPPED
#define CLD_STOPPED TU_CLD_STOPPED
#define CLD_CONTINUED TU_CLD_CONTINUED
#define SI_USER 0
#define SI_QUEUE (-1)
#define SI_TIMER (-2)
#define SI_MESGQ (-3)
#define SI_ASYNCIO (-4)
#define SI_KERNEL TU_SI_KERNEL
#define SIGEV_SIGNAL TU_SIGEV_SIGNAL
#define SIGEV_NONE TU_SIGEV_NONE
#define SIGEV_THREAD TU_SIGEV_THREAD

struct sigevent {
    union sigval sigev_value;
    int sigev_signo, sigev_notify;
    void (*sigev_notify_function)(union sigval);
    pthread_attr_t* sigev_notify_attributes;
};
typedef struct {
    void* ss_sp;
    int ss_flags;
    size_t ss_size;
} stack_t;

#ifdef __cplusplus
extern "C" {
#endif
int sigwait(const sigset_t*, int*);
int sigwaitinfo(const sigset_t*, siginfo_t*);
int sigtimedwait(const sigset_t*, siginfo_t*, const struct timespec*);
int sigqueue(pid_t, int, const union sigval);
int pthread_kill(pthread_t, int);
int sigaltstack(const stack_t*, stack_t*);
#ifdef __cplusplus
}
#endif
