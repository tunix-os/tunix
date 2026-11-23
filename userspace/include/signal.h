#pragma once
#include <tunix.h>
#include <pthread.h>

#define SS_ONSTACK TU_SS_ONSTACK
#define SS_DISABLE TU_SS_DISABLE
#define MINSIGSTKSZ TU_MINSIGSTKSZ
#define SIGSTKSZ 8192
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
int pthread_kill(pthread_t, int);
int sigaltstack(const stack_t*, stack_t*);
#ifdef __cplusplus
}
#endif
