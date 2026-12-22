// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <pthread.h>
#include <semaphore.h>
#include <tunix/ipc.h>
#if TUNIX_SELF_TESTS
namespace {
void check(bool ok, const char* text) {
    if (!ok) {
        write(2, "pshared: FAILED ", 16);
        write(2, text, strlen(text));
        write(2, "\n", 1);
        _exit(92);
    }
}

struct Shared {
    pthread_mutex_t mutex;
    pthread_cond_t condition;
    pthread_rwlock_t rwlock;
    sem_t ready, request, reply;
    unsigned phase, payload, count;
};

timespec deadline() {
    timespec time;
    check(!clock_gettime(CLOCK_MONOTONIC, &time), "clock");
    time.tv_nsec += 1000000;
    if (time.tv_nsec >= 1000000000) {
        time.tv_nsec -= 1000000000;
        ++time.tv_sec;
    }
    return time;
}
}

extern "C" void pshared_tests() {
    const int object = tunix_shm_create(4096, O_CLOEXEC);
    check(object >= 0, "shared storage");
    auto* shared =
        static_cast<Shared*>(mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
    check(shared != MAP_FAILED, "parent map");
    pthread_mutexattr_t ma;
    pthread_condattr_t ca;
    pthread_rwlockattr_t ra;
    check(!pthread_mutexattr_init(&ma) &&
              !pthread_mutexattr_setpshared(&ma, PTHREAD_PROCESS_SHARED) &&
              !pthread_mutexattr_settype(&ma, PTHREAD_MUTEX_ERRORCHECK),
          "mutex attributes");
    check(!pthread_condattr_init(&ca) &&
              !pthread_condattr_setpshared(&ca, PTHREAD_PROCESS_SHARED) &&
              !pthread_condattr_setclock(&ca, CLOCK_MONOTONIC),
          "condition attributes");
    check(!pthread_rwlockattr_init(&ra) &&
              !pthread_rwlockattr_setpshared(&ra, PTHREAD_PROCESS_SHARED),
          "rw attributes");
    check(!pthread_mutex_init(&shared->mutex, &ma) && !pthread_cond_init(&shared->condition, &ca) &&
              !pthread_rwlock_init(&shared->rwlock, &ra),
          "shared lock initialization");
    check(!sem_init(&shared->ready, 1, 0) && !sem_init(&shared->request, 1, 0) &&
              !sem_init(&shared->reply, 1, 0),
          "shared semaphore initialization");
    check(!pthread_mutex_lock(&shared->mutex) && !pthread_rwlock_wrlock(&shared->rwlock),
          "parent ownership before fork");
    const pid_t child = fork();
    check(child >= 0, "shared synchronization fork");
    if (!child) {
        auto* old = shared;
        check(!munmap(shared, 4096), "child removes old map");
        shared = static_cast<Shared*>(mmap(reinterpret_cast<void*>(0x6100000000ull), 4096,
                                           PROT_READ | PROT_WRITE, MAP_SHARED, object, 0));
        check(shared != MAP_FAILED && shared != old, "child maps at another address");
        check(pthread_mutex_unlock(&shared->mutex) == EPERM &&
                  pthread_mutex_trylock(&shared->mutex) == EBUSY &&
                  pthread_rwlock_unlock(&shared->rwlock) == EPERM,
              "kernel identities distinguish forked owners");
        check(!sem_post(&shared->ready), "child ownership checks complete");
        for (unsigned i = 1; i <= 64; ++i) {
            check(!pthread_mutex_lock(&shared->mutex), "child mutex");
            while (shared->phase != 1)
                check(!pthread_cond_wait(&shared->condition, &shared->mutex), "child condition");
            check(shared->payload == i, "condition payload");
            check(!pthread_rwlock_wrlock(&shared->rwlock), "child writer");
            ++shared->count;
            check(!pthread_rwlock_unlock(&shared->rwlock), "child writer release");
            shared->phase = 0;
            check(!pthread_cond_signal(&shared->condition) && !pthread_mutex_unlock(&shared->mutex),
                  "child condition handoff");
        }
        for (unsigned i = 0; i < 64; ++i) {
            check(!sem_wait(&shared->request), "child semaphore wait");
            ++shared->payload;
            check(!sem_post(&shared->reply), "child semaphore reply");
        }
        check(!munmap(shared, 4096), "child shared unmap");
        _exit(0);
    }
    check(!sem_wait(&shared->ready), "wait for child ownership checks");
    check(!pthread_rwlock_unlock(&shared->rwlock) && !pthread_mutex_unlock(&shared->mutex),
          "parent releases locks");
    for (unsigned i = 1; i <= 64; ++i) {
        check(!pthread_mutex_lock(&shared->mutex), "parent mutex");
        while (shared->phase != 0)
            check(!pthread_cond_wait(&shared->condition, &shared->mutex), "parent condition");
        shared->payload = i;
        shared->phase = 1;
        check(!pthread_cond_broadcast(&shared->condition) && !pthread_mutex_unlock(&shared->mutex),
              "parent condition handoff");
    }
    for (unsigned i = 0; i < 64; ++i)
        check(!sem_post(&shared->request) && !sem_wait(&shared->reply), "semaphore handoff");
    int status;
    check(waitpid(child, &status, 0) == child && !status, "shared child completion");
    check(!pthread_rwlock_rdlock(&shared->rwlock) && shared->count == 64 &&
              !pthread_rwlock_unlock(&shared->rwlock),
          "shared reader");
    check(!pthread_mutex_lock(&shared->mutex), "timed condition mutex");
    auto time = deadline();
    check(pthread_cond_timedwait(&shared->condition, &shared->mutex, &time) == ETIMEDOUT &&
              pthread_mutex_trylock(&shared->mutex) == EBUSY &&
              !pthread_mutex_unlock(&shared->mutex),
          "shared condition timeout reacquires mutex");
    time = deadline();
    check(sem_clockwait(&shared->request, CLOCK_MONOTONIC, &time) == -1 && errno == ETIMEDOUT,
          "shared semaphore monotonic timeout");
    check(!sem_destroy(&shared->ready) && !sem_destroy(&shared->request) &&
              !sem_destroy(&shared->reply) && !pthread_mutex_destroy(&shared->mutex) &&
              !pthread_cond_destroy(&shared->condition) && !pthread_rwlock_destroy(&shared->rwlock),
          "shared synchronization destruction");
    check(!pthread_mutexattr_destroy(&ma) && !pthread_condattr_destroy(&ca) &&
              !pthread_rwlockattr_destroy(&ra),
          "attribute cleanup");
    close(object);
    check(!munmap(shared, 4096), "parent shared unmap");
    const char done[] = "userspace: process-shared synchronization passed\n";
    write(1, done, sizeof(done) - 1);
}
#endif
