#pragma once
#include <tunix.h>

/* Native ABI version 1. Lifecycle, attributes and keys are implemented.
 * Synchronization and atfork declarations reserve later stages.
 * These are not Linux/glibc binary layouts.
 * Successful pthread operations return 0, failures return an errno value directly.
 * Object storage is private to libc and must not be copied while in use. */
#define TUNIX_PTHREAD_ABI_VERSION 1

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

#define PTHREAD_MUTEX_INITIALIZER                                                                  \
    {                                                                                              \
        { 0 }                                                                                      \
    }
#define PTHREAD_COND_INITIALIZER                                                                   \
    {                                                                                              \
        { 0 }                                                                                      \
    }
#define PTHREAD_RWLOCK_INITIALIZER                                                                 \
    {                                                                                              \
        { 0 }                                                                                      \
    }
#define PTHREAD_ONCE_INIT 0
#define PTHREAD_STACK_MIN 16384
#define PTHREAD_DESTRUCTOR_ITERATIONS 4
#define PTHREAD_KEYS_MAX 128

enum {
    PTHREAD_CREATE_JOINABLE = 0,
    PTHREAD_CREATE_DETACHED = 1,
    PTHREAD_PROCESS_PRIVATE = 0,
    PTHREAD_PROCESS_SHARED = 1,
    PTHREAD_MUTEX_NORMAL = 0,
    PTHREAD_MUTEX_ERRORCHECK = 1,
    PTHREAD_MUTEX_RECURSIVE = 2,
    PTHREAD_MUTEX_DEFAULT = PTHREAD_MUTEX_NORMAL
};

#ifdef __cplusplus
extern "C" {
#endif
int pthread_create(pthread_t*, const pthread_attr_t*, void* (*)(void*), void*);
pthread_t pthread_self(void);
int pthread_equal(pthread_t, pthread_t);
void pthread_exit(void*) __attribute__((noreturn));
int pthread_join(pthread_t, void**);
int pthread_detach(pthread_t);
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
int pthread_atfork(void (*)(void), void (*)(void), void (*)(void));
int pthread_mutex_init(pthread_mutex_t*, const pthread_mutexattr_t*);
int pthread_mutex_destroy(pthread_mutex_t*);
int pthread_mutex_lock(pthread_mutex_t*);
int pthread_mutex_trylock(pthread_mutex_t*);
int pthread_mutex_unlock(pthread_mutex_t*);
int pthread_cond_init(pthread_cond_t*, const pthread_condattr_t*);
int pthread_cond_destroy(pthread_cond_t*);
int pthread_cond_wait(pthread_cond_t*, pthread_mutex_t*);
int pthread_cond_timedwait(pthread_cond_t*, pthread_mutex_t*, const struct timespec*);
int pthread_cond_signal(pthread_cond_t*);
int pthread_cond_broadcast(pthread_cond_t*);
#ifdef __cplusplus
}
#endif
