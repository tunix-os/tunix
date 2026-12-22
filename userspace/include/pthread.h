// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix.h>
#include <sched.h>

/* Native lifecycle, attributes and key interfaces.
 * Synchronization supports private and shared objects; atfork handlers are ordered.
 * These are not Linux/glibc binary layouts.
 * Successful pthread operations return 0, failures return an errno value directly.
 * Object storage is private to libc and must not be copied while in use. */
#define TUNIX_PTHREAD_ABI_VERSION 2

typedef uint64_t pthread_t; /* Opaque identity, distinct from the kernel TID. */
typedef uint64_t pthread_key_t;

typedef struct {
    uint64_t __opaque[8];
} pthread_attr_t;

typedef struct {
    uint64_t __opaque[4];
} pthread_mutex_t;

typedef struct {
    uint64_t __opaque[8];
} pthread_cond_t;

typedef struct {
    uint64_t __opaque[8];
} pthread_rwlock_t;

typedef struct {
    uint64_t __opaque[2];
} pthread_mutexattr_t;

typedef struct {
    uint64_t __opaque[2];
} pthread_condattr_t;

typedef struct {
    uint64_t __opaque[2];
} pthread_rwlockattr_t;

typedef uint32_t pthread_once_t;
typedef struct { uint64_t __opaque[5]; } pthread_barrier_t;
typedef struct { unsigned __shared; } pthread_barrierattr_t;

#define PTHREAD_BARRIER_SERIAL_THREAD (-1)
#define PTHREAD_MUTEX_INITIALIZER {{0}}
#define PTHREAD_COND_INITIALIZER {{0}}
#define PTHREAD_RWLOCK_INITIALIZER {{0}}
#define PTHREAD_ONCE_INIT 0
#define PTHREAD_STACK_MIN 16384
#define PTHREAD_DESTRUCTOR_ITERATIONS 4
#define PTHREAD_KEYS_MAX 1024
#define PTHREAD_CANCELED ((void*)-1)

enum {
    PTHREAD_CANCEL_ENABLE = 0,
    PTHREAD_CANCEL_DISABLE = 1,
    PTHREAD_CANCEL_DEFERRED = 0,
    PTHREAD_CANCEL_ASYNCHRONOUS = 1
};

struct __tunix_cleanup_frame {
    void (*routine)(void*);
    void* argument;
    struct __tunix_cleanup_frame* previous;
};

/* A push/pop pair shares one lexical block, as required by POSIX. */
#define pthread_cleanup_push(routine, argument)                                     \
    do {                                                                            \
        struct __tunix_cleanup_frame __tunix_cleanup;                                \
        __tunix_cleanup_push(&__tunix_cleanup, (routine), (argument));
#define pthread_cleanup_pop(execute)                                                \
        __tunix_cleanup_pop(&__tunix_cleanup, (execute));                             \
    } while (0)

enum {
    PTHREAD_CREATE_JOINABLE = 0,
    PTHREAD_CREATE_DETACHED = 1,
    PTHREAD_PROCESS_PRIVATE = 0,
    PTHREAD_PROCESS_SHARED = 1,
    PTHREAD_MUTEX_NORMAL = 0,
    PTHREAD_MUTEX_ERRORCHECK = 1,
    PTHREAD_MUTEX_RECURSIVE = 2,
    PTHREAD_MUTEX_DEFAULT = PTHREAD_MUTEX_NORMAL,
    PTHREAD_MUTEX_STALLED = 0,
    PTHREAD_MUTEX_ROBUST = 1,
    PTHREAD_PRIO_NONE = 0,
    PTHREAD_PRIO_INHERIT = 1,
    PTHREAD_PRIO_PROTECT = 2
};

#ifdef __cplusplus
extern "C" {
#endif
int pthread_create(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
int pthread_cancel(pthread_t);
int pthread_setcancelstate(int, int*);
int pthread_setcanceltype(int, int*);
void pthread_testcancel(void);
void __tunix_cleanup_push(struct __tunix_cleanup_frame*, void (*)(void*), void*);
void __tunix_cleanup_pop(struct __tunix_cleanup_frame*, int);
pthread_t pthread_self(void);
int pthread_getcpuclockid(pthread_t, clockid_t*);
/** Choose eligible CPUs for a live thread in this process. No CPU reservation.
 * Size must equal sizeof(cpu_set_t); empty/unavailable masks return EINVAL.
 * The task is pinned by incarnation through scheduler handoff; stale handles
 * return ESRCH. These extensions return error numbers without changing errno.
 * @see docs/thread-affinity.md
 */
int pthread_setaffinity_np(pthread_t, size_t, const cpu_set_t*);
/** Snapshot eligible CPUs; concurrent changes may immediately supersede it. */
int pthread_getaffinity_np(pthread_t, size_t, cpu_set_t*);
int pthread_equal(pthread_t, pthread_t);
void pthread_exit(void*) __attribute__((noreturn));
int pthread_join(pthread_t, void**);
int pthread_detach(pthread_t);
enum { PTHREAD_INHERIT_SCHED, PTHREAD_EXPLICIT_SCHED };
enum { PTHREAD_SCOPE_SYSTEM, PTHREAD_SCOPE_PROCESS };
int pthread_getschedparam(pthread_t, int*, struct sched_param*);
int pthread_setschedparam(pthread_t, int, const struct sched_param*);
int pthread_setschedprio(pthread_t, int);
int pthread_attr_setinheritsched(pthread_attr_t*, int);
int pthread_attr_getinheritsched(const pthread_attr_t*, int*);
int pthread_attr_setschedpolicy(pthread_attr_t*, int);
int pthread_attr_getschedpolicy(const pthread_attr_t*, int*);
int pthread_attr_setschedparam(pthread_attr_t*, const struct sched_param*);
int pthread_attr_getschedparam(const pthread_attr_t*, struct sched_param*);
int pthread_attr_setscope(pthread_attr_t*, int);
int pthread_attr_getscope(const pthread_attr_t*, int*);
/** Snapshot a live pthread's effective stack, guard, detach state and scheduling.
 * Destroy the returned attributes with pthread_attr_destroy(). Main stack size
 * includes potential growth under the current rlimit and VM layout. */
int pthread_getattr_np(pthread_t, pthread_attr_t*);
int pthread_attr_init(pthread_attr_t*);
int pthread_attr_destroy(pthread_attr_t*);
int pthread_attr_setdetachstate(pthread_attr_t*, int);
int pthread_attr_getdetachstate(const pthread_attr_t*, int*);
int pthread_attr_setstacksize(pthread_attr_t*, size_t);
int pthread_attr_getstacksize(const pthread_attr_t*, size_t*);
int pthread_attr_setguardsize(pthread_attr_t*, size_t);
int pthread_attr_getguardsize(const pthread_attr_t*, size_t*);
int pthread_attr_setstack(pthread_attr_t*, void*, size_t);
int pthread_attr_getstack(const pthread_attr_t*, void**, size_t*);
int pthread_key_create(pthread_key_t*, void (*)(void*));
int pthread_key_delete(pthread_key_t);
void* pthread_getspecific(pthread_key_t);
int pthread_setspecific(pthread_key_t, const void*);
int pthread_once(pthread_once_t*, void (*)(void));
int pthread_barrierattr_init(pthread_barrierattr_t*);
int pthread_barrierattr_destroy(pthread_barrierattr_t*);
int pthread_barrierattr_getpshared(const pthread_barrierattr_t*, int*);
int pthread_barrierattr_setpshared(pthread_barrierattr_t*, int);
int pthread_barrier_init(pthread_barrier_t*, const pthread_barrierattr_t*, unsigned);
int pthread_barrier_destroy(pthread_barrier_t*);
int pthread_barrier_wait(pthread_barrier_t*);
int pthread_atfork(void (*)(void), void (*)(void), void (*)(void));
int pthread_mutexattr_init(pthread_mutexattr_t*);
int pthread_mutexattr_destroy(pthread_mutexattr_t*);
int pthread_mutexattr_settype(pthread_mutexattr_t*, int);
int pthread_mutexattr_gettype(const pthread_mutexattr_t*, int*);
int pthread_mutexattr_setpshared(pthread_mutexattr_t*, int);
int pthread_mutexattr_getpshared(const pthread_mutexattr_t*, int*);
int pthread_mutexattr_setrobust(pthread_mutexattr_t*, int);
int pthread_mutexattr_getrobust(const pthread_mutexattr_t*, int*);
int pthread_mutexattr_setprotocol(pthread_mutexattr_t*, int);
int pthread_mutexattr_getprotocol(const pthread_mutexattr_t*, int*);
int pthread_mutexattr_setprioceiling(pthread_mutexattr_t*, int);
int pthread_mutexattr_getprioceiling(const pthread_mutexattr_t*, int*);
int pthread_mutex_setprioceiling(pthread_mutex_t*, int, int*);
int pthread_mutex_getprioceiling(const pthread_mutex_t*, int*);
int pthread_condattr_init(pthread_condattr_t*);
int pthread_condattr_destroy(pthread_condattr_t*);
int pthread_condattr_setclock(pthread_condattr_t*, clockid_t);
int pthread_condattr_getclock(const pthread_condattr_t*, clockid_t*);
int pthread_condattr_setpshared(pthread_condattr_t*, int);
int pthread_condattr_getpshared(const pthread_condattr_t*, int*);
int pthread_rwlockattr_init(pthread_rwlockattr_t*);
int pthread_rwlockattr_destroy(pthread_rwlockattr_t*);
int pthread_rwlockattr_setpshared(pthread_rwlockattr_t*, int);
int pthread_rwlockattr_getpshared(const pthread_rwlockattr_t*, int*);
int pthread_mutex_clocklock(pthread_mutex_t*, clockid_t, const struct timespec*);
int pthread_mutex_timedlock(pthread_mutex_t*, const struct timespec*);
int pthread_cond_clockwait(pthread_cond_t*, pthread_mutex_t*, clockid_t, const struct timespec*);
int pthread_rwlock_init(pthread_rwlock_t*, const pthread_rwlockattr_t*);
int pthread_rwlock_destroy(pthread_rwlock_t*);
int pthread_rwlock_rdlock(pthread_rwlock_t*);
int pthread_rwlock_wrlock(pthread_rwlock_t*);
int pthread_rwlock_tryrdlock(pthread_rwlock_t*);
int pthread_rwlock_trywrlock(pthread_rwlock_t*);
int pthread_rwlock_timedrdlock(pthread_rwlock_t*, const struct timespec*);
int pthread_rwlock_timedwrlock(pthread_rwlock_t*, const struct timespec*);
int pthread_rwlock_clockrdlock(pthread_rwlock_t*, clockid_t, const struct timespec*);
int pthread_rwlock_clockwrlock(pthread_rwlock_t*, clockid_t, const struct timespec*);
int pthread_rwlock_unlock(pthread_rwlock_t*);
int pthread_mutex_init(pthread_mutex_t*, const pthread_mutexattr_t*);
int pthread_mutex_destroy(pthread_mutex_t*);
int pthread_mutex_lock(pthread_mutex_t*);
int pthread_mutex_trylock(pthread_mutex_t*);
int pthread_mutex_unlock(pthread_mutex_t*);
int pthread_mutex_consistent(pthread_mutex_t*);
int pthread_cond_init(pthread_cond_t*, const pthread_condattr_t*);
int pthread_cond_destroy(pthread_cond_t*);
int pthread_cond_wait(pthread_cond_t*, pthread_mutex_t*);
int pthread_cond_timedwait(pthread_cond_t*, pthread_mutex_t*, const struct timespec*);
int pthread_cond_signal(pthread_cond_t*);
int pthread_cond_broadcast(pthread_cond_t*);
#ifdef __cplusplus
}
#endif
