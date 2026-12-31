// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <pthread.h>
#include <stdio.h>
#include <semaphore.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <tunix/sync.h>
#if TUNIX_SELF_TESTS
namespace {
void check(bool ok, const char* message) {
    if (!ok) {
        write(2, "sync: FAILED ", 13);
        write(2, message, strlen(message));
        write(2, "\n", 1);
        _exit(98);
    }
}

pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t cond = PTHREAD_COND_INITIALIZER;
pthread_rwlock_t rw = PTHREAD_RWLOCK_INITIALIZER;
pthread_once_t once = PTHREAD_ONCE_INIT;
sem_t ready, go;
unsigned count, waiting, turn;
uint32_t calls, signal_done;
pid_t signal_tid;

void check_auto_wait(bool lock_wait) {
    tunix_sync_stats stats;
    tunix_sync_get_stats(&stats, 0);
    tunix_wait_info info{};
    check(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAIT_INFO, uintptr_t(&info), 0, 0, 0, 0),
          "AUTO wait capabilities");
    const auto usable = tunix_sync_usable_waits();
    if (info.cpus < 2) {
        check(!stats.hardware_attempts && !stats.pauses, "AUTO single-CPU parking");
    } else if ((usable & TU_WAIT_MWAITX) || ((usable & TU_WAIT_WAITPKG) && !lock_wait)) {
        check(stats.hardware_attempts && !stats.pauses, "AUTO qualified hardware wait");
    } else {
        check(!stats.hardware_attempts && stats.pauses, "AUTO PAUSE selection");
    }
}

void* auto_lock_waits(void*) {
    // The parent holds both objects until join: neither timeout races unlock.
    const timespec expired{0, 0};
    tunix_sync_stats stats;
    tunix_sync_get_stats(&stats, 1);
    check(pthread_mutex_clocklock(&mutex, CLOCK_MONOTONIC, &expired) == ETIMEDOUT,
          "AUTO mutex timeout");
    check_auto_wait(true);
    tunix_sync_get_stats(&stats, 1);
    check(pthread_rwlock_clockrdlock(&rw, CLOCK_MONOTONIC, &expired) == ETIMEDOUT,
          "AUTO RW timeout");
    check_auto_wait(true);
    return nullptr;
}

void* increment(void*) {
    for (unsigned i = 0; i < 2000; ++i) {
        check(!pthread_mutex_lock(&mutex), "mutex lock");
        ++count;
        check(!pthread_mutex_unlock(&mutex), "mutex unlock");
    }
    return nullptr;
}

void* wrong_owner(void*) {
    check(pthread_mutex_unlock(&mutex) == EPERM, "foreign unlock");
    check(pthread_mutex_trylock(&mutex) == EBUSY, "foreign trylock");
    const timespec expired{0, 0};
    check(pthread_mutex_clocklock(&mutex, CLOCK_MONOTONIC, &expired) == ETIMEDOUT,
          "mutex absolute expiry");
    return nullptr;
}

void* condition_worker(void*) {
    check(!pthread_mutex_lock(&mutex), "condition lock");
    ++waiting;
    check(!sem_post(&ready), "condition ready");
    while (!count)
        check(!pthread_cond_wait(&cond, &mutex), "condition wait");
    --count;
    check(!pthread_mutex_unlock(&mutex), "condition unlock");
    return nullptr;
}

void* ping(void* argument) {
    const auto id = uintptr_t(argument);
    for (unsigned i = 0; i < 200; ++i) {
        check(!pthread_mutex_lock(&mutex), "ping lock");
        while (turn != id)
            check(!pthread_cond_wait(&cond, &mutex), "ping wait");
        turn = 1 - id;
        check(!pthread_cond_signal(&cond), "ping signal");
        check(!pthread_mutex_unlock(&mutex), "ping unlock");
    }
    return nullptr;
}

void initialize() {
    ++calls;
    count = 0xfeed;
}

void abandon() {
    if (__atomic_fetch_add(&calls, 1, __ATOMIC_RELAXED) == 0)
        pthread_exit(reinterpret_cast<void*>(37));
    count = 0xface;
}

void* do_once(void* argument) {
    check(!pthread_once(&once, argument ? abandon : initialize), "once");
    check(count == (argument ? 0xfaceu : 0xfeedu), "once publication");
    return nullptr;
}

pthread_once_t nested_outer = PTHREAD_ONCE_INIT, nested_inner = PTHREAD_ONCE_INIT;
unsigned outer_calls, inner_calls, nested_value;

void initialize_inner() {
    if (++inner_calls == 1)
        pthread_exit(nullptr);
    nested_value = 17;
}

void initialize_outer() {
    ++outer_calls;
    check(!pthread_once(&nested_inner, initialize_inner), "nested inner once");
}

void* nested_once(void*) {
    check(!pthread_once(&nested_outer, initialize_outer) && nested_value == 17,
          "nested once publication");
    return nullptr;
}

void* rw_foreign(void*) {
    const timespec expired{0, 0};
    check(pthread_rwlock_unlock(&rw) == EPERM, "foreign writer unlock");
    check(pthread_rwlock_tryrdlock(&rw) == EBUSY && pthread_rwlock_trywrlock(&rw) == EBUSY,
          "rw try while exclusive");
    check(pthread_rwlock_clockrdlock(&rw, CLOCK_MONOTONIC, &expired) == ETIMEDOUT &&
              pthread_rwlock_clockwrlock(&rw, CLOCK_MONOTONIC, &expired) == ETIMEDOUT,
          "rw absolute timeouts");
    return nullptr;
}

void* semaphore_worker(void*) {
    check(!sem_post(&ready), "semaphore ready");
    check(!sem_wait(&go), "semaphore wait");
    __atomic_add_fetch(&count, 1u, __ATOMIC_RELAXED);
    return nullptr;
}

void* rw_worker(void* argument) {
    const bool writer = argument != nullptr;
    for (unsigned i = 0; i < 300; ++i) {
        if (writer) {
            check(!pthread_rwlock_wrlock(&rw), "write lock");
            check(count == turn, "writer exclusion");
            ++count;
            asm volatile("pause" ::: "memory");
            ++turn;
        } else {
            check(!pthread_rwlock_rdlock(&rw), "read lock");
            check(!pthread_rwlock_rdlock(&rw), "recursive read lock");
            check(count == turn, "reader exclusion");
            check(!pthread_rwlock_unlock(&rw), "recursive read unlock");
        }
        check(!pthread_rwlock_unlock(&rw), "rw unlock");
    }
    return nullptr;
}

void join(pthread_t* threads, unsigned n) {
    for (unsigned i = 0; i < n; ++i)
        check(!pthread_join(threads[i], nullptr), "join");
}

void spawn(pthread_t* threads, unsigned n, void* (*function)(void*), void* argument = nullptr) {
    for (unsigned i = 0; i < n; ++i)
        check(!pthread_create(threads + i, nullptr, function, argument), "create");
}

void interrupted(int) {
    sem_post(&ready);
}

void unblock_test_signal() {
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGUSR1);
    check(!pthread_sigmask(SIG_UNBLOCK, &mask, nullptr), "unblock test signal");
}

void* interrupt_sem(void*) {
    unblock_test_signal();
    __atomic_store_n(&signal_tid, gettid(), __ATOMIC_RELEASE);
    timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    ++time.tv_sec;
    check(sem_clockwait(&go, CLOCK_MONOTONIC, &time) == -1 && errno == EINTR, "semaphore EINTR");
    __atomic_store_n(&signal_done, 1u, __ATOMIC_RELEASE);
    return nullptr;
}

void* interrupt_condition(void*) {
    unblock_test_signal();
    __atomic_store_n(&signal_tid, gettid(), __ATOMIC_RELEASE);
    pthread_mutex_lock(&mutex);
    sem_post(&ready);
    timespec time;
    clock_gettime(CLOCK_MONOTONIC, &time);
    time.tv_nsec += 20000000;
    if (time.tv_nsec >= 1000000000) {
        ++time.tv_sec;
        time.tv_nsec -= 1000000000;
    }
    check(pthread_cond_clockwait(&cond, &mutex, CLOCK_MONOTONIC, &time) == ETIMEDOUT,
          "condition retries signals with original deadline");
    check(pthread_mutex_trylock(&mutex) == EBUSY, "timed condition reacquires mutex");
    pthread_mutex_unlock(&mutex);
    __atomic_store_n(&signal_done, 1u, __ATOMIC_RELEASE);
    return nullptr;
}

int race_result;

void* timeout_race(void*) {
    check(!pthread_mutex_lock(&mutex), "timeout race lock");
    timespec until;
    clock_gettime(CLOCK_MONOTONIC, &until);
    until.tv_nsec += 1000000;
    if (until.tv_nsec >= 1000000000) {
        ++until.tv_sec;
        until.tv_nsec -= 1000000000;
    }
    sem_post(&ready);
    race_result = pthread_cond_clockwait(&cond, &mutex, CLOCK_MONOTONIC, &until);
    check(race_result == 0 || race_result == ETIMEDOUT, "timeout race result");
    check(pthread_mutex_trylock(&mutex) == EBUSY, "timeout race reacquisition");
    pthread_mutex_unlock(&mutex);
    return nullptr;
}

void condition_races() {
    check(!sem_init(&ready, 0, 0), "race ready");
    for (unsigned i = 0; i < 64; ++i) {
        pthread_t t;
        spawn(&t, 1, timeout_race);
        sem_wait(&ready);
        if (i & 1) {
            const timespec delay{0, 1000000};
            nanosleep(&delay, nullptr);
        }
        pthread_mutex_lock(&mutex);
        check(!pthread_cond_signal(&cond), "timeout race signal");
        pthread_mutex_unlock(&mutex);
        join(&t, 1);
        // No notification may leak into a later waiter using the same stack.
        const timespec expired{0, 0};
        pthread_mutex_lock(&mutex);
        check(pthread_cond_clockwait(&cond, &mutex, CLOCK_MONOTONIC, &expired) == ETIMEDOUT,
              "no retained notification or reused stack wake");
        pthread_mutex_unlock(&mutex);
    }
    check(!sem_destroy(&ready), "race ready destroy");
}

void attributes() {
    pthread_mutexattr_t ma;
    pthread_condattr_t ca;
    pthread_rwlockattr_t ra;
    check(!pthread_mutexattr_init(&ma) && !pthread_condattr_init(&ca) &&
              !pthread_rwlockattr_init(&ra),
          "attribute init");
    check(!pthread_mutexattr_setpshared(&ma, PTHREAD_PROCESS_SHARED) &&
              !pthread_condattr_setpshared(&ca, PTHREAD_PROCESS_SHARED) &&
              !pthread_rwlockattr_setpshared(&ra, PTHREAD_PROCESS_SHARED),
          "shared attributes");
    int shared;
    check(!pthread_mutexattr_getpshared(&ma, &shared) && shared == PTHREAD_PROCESS_SHARED &&
              !pthread_condattr_getpshared(&ca, &shared) && shared == PTHREAD_PROCESS_SHARED &&
              !pthread_rwlockattr_getpshared(&ra, &shared) && shared == PTHREAD_PROCESS_SHARED,
          "shared attribute query");
    check(!pthread_mutexattr_setpshared(&ma, PTHREAD_PROCESS_PRIVATE) &&
              !pthread_condattr_setpshared(&ca, PTHREAD_PROCESS_PRIVATE) &&
              !pthread_rwlockattr_setpshared(&ra, PTHREAD_PROCESS_PRIVATE),
          "private attribute reset");
    if (sched_get_priority_max(SCHED_FIFO) < 0)
        check(pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_INHERIT) == ENOTSUP,
              "unsupported mutex priority inheritance");
    else {
        int protocol;
        check(!pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_INHERIT) &&
                  !pthread_mutexattr_getprotocol(&ma, &protocol) &&
                  protocol == PTHREAD_PRIO_INHERIT &&
                  !pthread_mutexattr_setprotocol(&ma, PTHREAD_PRIO_NONE),
              "mutex protocol round trip");
    }
    clockid_t clock = -1;
    check(!pthread_condattr_getclock(&ca, &clock) && clock == CLOCK_REALTIME,
          "POSIX realtime default");
    check(!pthread_cond_destroy(&cond), "replace initial condition");
    check(!pthread_condattr_setclock(&ca, CLOCK_MONOTONIC) && !pthread_cond_init(&cond, &ca),
          "monotonic condition");
    const timespec expired{0, 0}, invalid{0, 1000000000};
    check(!pthread_mutex_lock(&mutex), "expired condition lock");
    errno = 73;
    check(pthread_cond_timedwait(&cond, &mutex, &expired) == ETIMEDOUT && errno == 73,
          "expired condition/errno");
    check(pthread_cond_clockwait(&cond, &mutex, CLOCK_MONOTONIC, &invalid) == EINVAL,
          "invalid condition time");
    check(pthread_cond_clockwait(&cond, &mutex, CLOCK_REALTIME, &expired) == ETIMEDOUT,
          "expired realtime condition");
    check(pthread_mutex_trylock(&mutex) == EBUSY && !pthread_mutex_unlock(&mutex),
          "expired condition reacquires");
    check(!pthread_mutex_destroy(&mutex), "replace normal mutex");
    for (int kind = PTHREAD_MUTEX_ERRORCHECK; kind <= PTHREAD_MUTEX_RECURSIVE; ++kind) {
        check(!pthread_mutexattr_settype(&ma, kind) && !pthread_mutex_init(&mutex, &ma),
              "mutex kind init");
        check(!pthread_mutex_lock(&mutex) && pthread_mutex_destroy(&mutex) == EBUSY,
              "mutex busy destroy");
        if (kind == PTHREAD_MUTEX_RECURSIVE) {
            check(!pthread_mutex_lock(&mutex), "recursive lock");
            check(pthread_cond_timedwait(&cond, &mutex, &expired) == EINVAL,
                  "condition rejects multiply held recursive mutex");
            check(!pthread_mutex_unlock(&mutex), "recursive unlock");
        } else
            check(pthread_mutex_lock(&mutex) == EDEADLK, "errorcheck self-lock");
        pthread_t t;
        spawn(&t, 1, wrong_owner);
        join(&t, 1);
        check(!pthread_mutex_unlock(&mutex) && pthread_mutex_unlock(&mutex) == EPERM,
              "owner unlock");
        check(!pthread_mutex_destroy(&mutex), "mutex destroy");
    }
    check(!pthread_mutex_init(&mutex, nullptr), "normal reinit");
    check(!pthread_mutexattr_destroy(&ma) && !pthread_condattr_destroy(&ca) &&
              !pthread_rwlockattr_destroy(&ra),
          "attribute destroy");
}

void suite(int mode) {
    check(!tunix_sync_set_wait(mode), "select wait backend");
    tunix_wait_info info{};
    check(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAIT_INFO, uintptr_t(&info), 0, 0, 0, 0),
          "bounded wait capabilities");
    const bool attempted = info.cpus > 1 && tunix_sync_usable_waits() && mode != TUNIX_SYNC_PARK &&
                           mode != TUNIX_SYNC_PAUSE;
    uint32_t probe = 1;
    check(tunix_monitor32(&probe, 1) == attempted && tunix_monitor32(&probe, 0) == attempted &&
              !tunix_monitor32(nullptr, 0),
          "bounded wait uses only a qualified hardware backend");
    pthread_t threads[12];
    count = 0;
    spawn(threads, 12, increment);
    join(threads, 12);
    check(count == 24000, "contended count");
    check(!sem_init(&ready, 0, 0) && !sem_init(&go, 0, 0), "semaphore init");
    count = waiting = 0;
    spawn(threads, 12, condition_worker);
    for (unsigned i = 0; i < 12; ++i)
        check(!sem_wait(&ready), "all condition waiters ready");
    check(!pthread_mutex_lock(&mutex), "broadcast lock");
    check(waiting == 12 && pthread_cond_destroy(&cond) == EBUSY, "condition busy destroy");
    pthread_mutex_t other = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_lock(&other);
    const timespec expired{0, 0};
    check(pthread_cond_clockwait(&cond, &other, CLOCK_MONOTONIC, &expired) == EINVAL &&
              pthread_mutex_trylock(&other) == EBUSY,
          "condition mutex binding");
    pthread_mutex_unlock(&other);
    pthread_mutex_destroy(&other);
    count = 12;
    check(!pthread_cond_broadcast(&cond), "broadcast");
    check(!pthread_mutex_unlock(&mutex), "broadcast unlock");
    join(threads, 12);
    check(!count, "broadcast released all");
    turn = 0;
    spawn(threads, 1, ping);
    spawn(threads + 1, 1, ping, reinterpret_cast<void*>(1));
    join(threads, 2);
    once = calls = 0;
    spawn(threads, 12, do_once);
    join(threads, 12);
    check(calls == 1, "one initializer");
    once = calls = 0;
    spawn(threads, 12, do_once, reinterpret_cast<void*>(1));
    join(threads, 12);
    check(calls == 2, "initializer exit recovery");
    count = 0;
    spawn(threads, 12, semaphore_worker);
    for (unsigned i = 0; i < 12; ++i)
        sem_wait(&ready);
    for (unsigned i = 0; i < 12; ++i)
        check(!sem_post(&go), "semaphore post");
    join(threads, 12);
    check(count == 12, "semaphore token accounting");
    count = turn = 0;
    spawn(threads, 6, rw_worker);
    spawn(threads + 6, 6, rw_worker, reinterpret_cast<void*>(1));
    join(threads, 12);
    check(count == 1800 && turn == count, "rw accounting");
    check(!sem_destroy(&ready) && !sem_destroy(&go), "semaphore destroy");
}
}

namespace {
struct RobustTest {
    pthread_mutex_t mutex;
    sem_t entered;
    unsigned completed;
};

void* recover_mutex(void* argument) {
    auto& test = *static_cast<RobustTest*>(argument);
    check(!sem_post(&test.entered), "publish robust waiter");
    const auto error = pthread_mutex_lock(&test.mutex);
    check(!error ||
              (error == EOWNERDEAD && !test.completed && !pthread_mutex_consistent(&test.mutex)),
          "recover dead shared owner");
    ++test.completed;
    check(!pthread_mutex_unlock(&test.mutex), "release restored mutex");
    return nullptr;
}

void robust_mutexes() {
    pthread_mutexattr_t attributes;
    int mode;
    check(!pthread_mutexattr_init(&attributes) &&
              !pthread_mutexattr_setrobust(&attributes, PTHREAD_MUTEX_ROBUST) &&
              !pthread_mutexattr_getrobust(&attributes, &mode) && mode == PTHREAD_MUTEX_ROBUST,
          "robust mutex attributes");

    // The robust list must handle workloads exceeding a small fixed entry limit.
    constexpr unsigned locks = 2304;
    auto* list = static_cast<pthread_mutex_t*>(mmap(nullptr, locks * sizeof(pthread_mutex_t),
                                                    PROT_READ | PROT_WRITE,
                                                    MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(list != MAP_FAILED, "allocate large robust list");
    for (unsigned i = 0; i < locks; ++i)
        check(!pthread_mutex_init(&list[i], &attributes), "initialize robust lock");
    pthread_t owner;
    check(!pthread_create(
              &owner, nullptr,
              [](void* argument) -> void* {
                  auto* list = static_cast<pthread_mutex_t*>(argument);
                  for (unsigned i = 0; i < locks; ++i)
                      check(!pthread_mutex_lock(&list[i]), "take robust lock");
                  return nullptr;
              },
              list) &&
              !pthread_join(owner, nullptr),
          "retire robust owner thread");
    for (unsigned i = 0; i < locks; ++i) {
        check(pthread_mutex_lock(&list[i]) == EOWNERDEAD, "each abandoned lock is recoverable");
        if (i & 1) {
            check(!pthread_mutex_consistent(&list[i]) && !pthread_mutex_unlock(&list[i]) &&
                      !pthread_mutex_lock(&list[i]) && !pthread_mutex_unlock(&list[i]),
                  "repair survives uncontended reuse");
        } else {
            check(!pthread_mutex_unlock(&list[i]) &&
                      pthread_mutex_trylock(&list[i]) == ENOTRECOVERABLE,
                  "release without repair becomes unrecoverable");
        }
        check(!pthread_mutex_destroy(&list[i]), "destroy retired robust mutex");
    }
    check(!munmap(list, locks * sizeof(*list)), "release large robust list");

    const int backing = shm_open("/pthread-robust-test", O_CREAT | O_EXCL | O_RDWR, 0600);
    check(backing >= 0 && !shm_unlink("/pthread-robust-test") && !ftruncate(backing, 4096),
          "create shared robust backing");
    auto* shared = static_cast<RobustTest*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, backing, 0));
    check(shared != MAP_FAILED && !close(backing) &&
              !sem_init(&shared->entered, PTHREAD_PROCESS_SHARED, 0) &&
              !pthread_mutexattr_setpshared(&attributes, PTHREAD_PROCESS_SHARED) &&
              !pthread_mutex_init(&shared->mutex, &attributes) &&
              !pthread_mutexattr_destroy(&attributes),
          "allocate process-shared robust mutex");
    const pid_t child = fork();
    check(child >= 0, "fork robust owner");
    if (!child) {
        check(!pthread_mutex_lock(&shared->mutex) && !sem_post(&shared->entered),
              "child holds shared robust mutex");
        for (;;)
            pause();
    }
    check(!sem_wait(&shared->entered), "child admitted as robust owner");
    pthread_t waiters[4];
    for (auto& waiter : waiters)
        check(!pthread_create(&waiter, nullptr, recover_mutex, shared) &&
                  !sem_wait(&shared->entered),
              "start shared robust contender");
    const timespec settle{0, 5000000};
    check(!nanosleep(&settle, nullptr) && !kill(child, SIGKILL), "kill parked robust owner");
    for (auto& waiter : waiters)
        check(!pthread_join(waiter, nullptr), "retire shared robust contender");
    int status;
    check(waitpid(child, &status, 0) == child && WIFSIGNALED(status) &&
              shared->completed == sizeof(waiters) / sizeof(*waiters),
          "robust owner death wakes all sequentially");
    check(!sem_destroy(&shared->entered) && !pthread_mutex_destroy(&shared->mutex) &&
              !munmap(shared, 4096),
          "retire shared robust fixture");
    constexpr char marker[] = "userspace: private and shared robust mutex recovery passed\n";
    write(1, marker, sizeof(marker) - 1);
}

struct WallWaitTest {
    sem_t ready, blocked;
    timespec deadline;
    int result = -1;
    int sleeper = -1;
};

void* await_wall_deadline(void* raw) {
    auto& test = *static_cast<WallWaitTest*>(raw);
    check(!sem_post(&test.ready), "publish realtime waiter");
    const int result = sem_timedwait(&test.blocked, &test.deadline) == 0 ? 0 : errno;
    __atomic_store_n(&test.result, result, __ATOMIC_RELEASE);
    return nullptr;
}

void* sleep_until_wall_deadline(void* raw) {
    auto& test = *static_cast<WallWaitTest*>(raw);
    check(!sem_post(&test.ready), "publish realtime sleeper");
    const int result = clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &test.deadline, nullptr);
    __atomic_store_n(&test.sleeper, result, __ATOMIC_RELEASE);
    return nullptr;
}

void realtime_deadlines() {
    const timespec past{};
    pthread_mutex_t lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_cond_t condition = PTHREAD_COND_INITIALIZER;
    pthread_rwlock_t rwlock = PTHREAD_RWLOCK_INITIALIZER;
    sem_t available;
    check(!sem_init(&available, 0, 1), "realtime semaphore init");
    tunix_sync_stats stats;
    tunix_sync_get_stats(&stats, 1);
    check(!pthread_mutex_timedlock(&lock, &past) && !pthread_mutex_unlock(&lock) &&
              !pthread_rwlock_timedrdlock(&rwlock, &past) && !pthread_rwlock_unlock(&rwlock) &&
              !pthread_rwlock_timedwrlock(&rwlock, &past) && !pthread_rwlock_unlock(&rwlock) &&
              !sem_timedwait(&available, &past),
          "available objects succeed with an expired deadline");
    tunix_sync_get_stats(&stats, 0);
    check(!stats.waits && !stats.wakes && !stats.hardware_attempts && !stats.pauses,
          "uncontended timed waits avoid parks and speculation");
    check(!pthread_mutex_lock(&lock) &&
              pthread_cond_timedwait(&condition, &lock, &past) == ETIMEDOUT &&
              !pthread_mutex_unlock(&lock) && !pthread_cond_destroy(&condition) &&
              !pthread_mutex_destroy(&lock) && !pthread_rwlock_destroy(&rwlock) &&
              sem_timedwait(&available, &past) == -1 && errno == ETIMEDOUT &&
              !sem_destroy(&available),
          "default realtime timeout paths");

    timespec wall, before;
    check(!clock_gettime(CLOCK_MONOTONIC, &before) && !clock_gettime(CLOCK_REALTIME, &wall),
          "read clock anchors");
    WallWaitTest test{};
    check(!sem_init(&test.ready, 0, 0) && !sem_init(&test.blocked, 0, 0), "clock step semaphores");
    test.deadline = wall;
    test.deadline.tv_nsec += 120000000;
    if (test.deadline.tv_nsec >= 1000000000) {
        test.deadline.tv_nsec -= 1000000000;
        ++test.deadline.tv_sec;
    }
    pthread_t waiter, sleeper;
    const timespec enroll{0, 10000000}, old_deadline{0, 160000000};
    const timespec backward{wall.tv_sec - 2, wall.tv_nsec};
    const timespec forward{wall.tv_sec + 2, wall.tv_nsec};
    check(!pthread_create(&waiter, nullptr, await_wall_deadline, &test) &&
              !pthread_create(&sleeper, nullptr, sleep_until_wall_deadline, &test) &&
              !sem_wait(&test.ready) && !sem_wait(&test.ready) && !nanosleep(&enroll, nullptr) &&
              !clock_settime(CLOCK_REALTIME, &backward),
          "step wall clock before expiry");
    check(!nanosleep(&old_deadline, nullptr) &&
              __atomic_load_n(&test.result, __ATOMIC_ACQUIRE) == -1 &&
              __atomic_load_n(&test.sleeper, __ATOMIC_ACQUIRE) == -1,
          "backward step extends an armed deadline past its old monotonic target");
    check(!clock_settime(CLOCK_REALTIME, &forward) && !pthread_join(waiter, nullptr) &&
              !pthread_join(sleeper, nullptr) && test.result == ETIMEDOUT && !test.sleeper,
          "forward step expires a realtime futex and absolute sleep");
    timespec after;
    check(!clock_gettime(CLOCK_MONOTONIC, &after), "monotonic after wall-clock steps");
    wall.tv_sec += after.tv_sec - before.tv_sec;
    wall.tv_nsec += after.tv_nsec - before.tv_nsec;
    if (wall.tv_nsec < 0) {
        wall.tv_nsec += 1000000000;
        --wall.tv_sec;
    } else if (wall.tv_nsec >= 1000000000) {
        wall.tv_nsec -= 1000000000;
        ++wall.tv_sec;
    }
    check(!clock_settime(CLOCK_REALTIME, &wall) && !sem_destroy(&test.blocked) &&
              !sem_destroy(&test.ready),
          "restore wall clock");
    errno = EDOM;
    timespec untouched{7, 8};
    check(!clock_nanosleep(CLOCK_REALTIME, TIMER_ABSTIME, &past, &untouched) &&
              untouched.tv_sec == 7 && untouched.tv_nsec == 8 && errno == EDOM &&
              clock_nanosleep(CLOCK_MONOTONIC, 2, &past, nullptr) == EINVAL,
          "clock_nanosleep return convention and absolute remainder");
    write(1, "userspace: realtime deadline clock steps passed\n",
          sizeof("userspace: realtime deadline clock steps passed\n") - 1);
}

struct BarrierTest {
    pthread_barrier_t barrier;
    unsigned serial;
};

void* barrier_rounds(void* storage) {
    auto& test = *static_cast<BarrierTest*>(storage);
    for (unsigned i = 0; i < 256; ++i) {
        const int result = pthread_barrier_wait(&test.barrier);
        check(!result || result == PTHREAD_BARRIER_SERIAL_THREAD, "barrier wait");
        if (result == PTHREAD_BARRIER_SERIAL_THREAD)
            __atomic_add_fetch(&test.serial, 1u, __ATOMIC_RELAXED);
    }
    return nullptr;
}

void barriers() {
    BarrierTest test{};
    pthread_t threads[32];
    check(!pthread_barrier_init(&test.barrier, nullptr, sizeof(threads) / sizeof(*threads) + 1),
          "private barrier init");
    for (auto& thread : threads)
        check(!pthread_create(&thread, nullptr, barrier_rounds, &test), "barrier participant");
    barrier_rounds(&test);
    for (auto thread : threads)
        check(!pthread_join(thread, nullptr), "barrier participant join");
    check(test.serial == 256 && !pthread_barrier_destroy(&test.barrier), "private barrier rounds");

    const int backing = shm_open("/pthread-barrier-test", O_CREAT | O_EXCL | O_RDWR, 0600);
    check(backing >= 0 && !shm_unlink("/pthread-barrier-test") &&
              !ftruncate(backing, sizeof(BarrierTest)),
          "shared barrier object");
    auto* shared = static_cast<BarrierTest*>(
        mmap(nullptr, sizeof(BarrierTest), PROT_READ | PROT_WRITE, MAP_SHARED, backing, 0));
    check(shared != MAP_FAILED && !close(backing), "shared barrier backing");
    pthread_barrierattr_t attr;
    check(!pthread_barrierattr_init(&attr) &&
              !pthread_barrierattr_setpshared(&attr, PTHREAD_PROCESS_SHARED) &&
              !pthread_barrier_init(&shared->barrier, &attr, 2) &&
              !pthread_barrierattr_destroy(&attr),
          "shared barrier init");
    const auto child = fork();
    check(child >= 0, "shared barrier fork");
    if (!child) {
        barrier_rounds(shared);
        _exit(0);
    }
    barrier_rounds(shared);
    int status;
    check(waitpid(child, &status, 0) == child && !status && shared->serial == 256,
          "shared barrier rounds");
    check(!pthread_barrier_destroy(&shared->barrier) && !munmap(shared, sizeof(*shared)),
          "shared barrier cleanup");
}

void priority_ceilings() {
    if (sched_get_priority_max(SCHED_FIFO) < 0)
        return;
    check(sysconf(_SC_THREAD_PRIO_PROTECT) == 200809L &&
              sysconf(_SC_THREAD_ROBUST_PRIO_PROTECT) == 200809L,
          "ceiling feature queries");
    pthread_mutexattr_t attributes;
    pthread_mutex_t lock;
    int value = -1;
    check(!pthread_mutexattr_init(&attributes) &&
              !pthread_mutexattr_getprotocol(&attributes, &value) && value == PTHREAD_PRIO_NONE &&
              !pthread_mutexattr_setprotocol(&attributes, PTHREAD_PRIO_PROTECT) &&
              !pthread_mutexattr_setprioceiling(&attributes, 20) &&
              !pthread_mutexattr_getprioceiling(&attributes, &value) && value == 20 &&
              !pthread_mutexattr_settype(&attributes, PTHREAD_MUTEX_RECURSIVE) &&
              !pthread_mutex_init(&lock, &attributes),
          "ceiling attribute round trip");

    const auto self = pthread_self();
    cpu_set_t previous{}, single{};
    check(!pthread_getaffinity_np(self, sizeof(previous), &previous) && previous.__bits,
          "ceiling test affinity");
    single.__bits = previous.__bits & -previous.__bits;
    check(!pthread_setaffinity_np(self, sizeof(single), &single), "single-CPU ceiling test");
    check(!pthread_mutex_lock(&lock) && !pthread_mutex_trylock(&lock) &&
              !pthread_mutex_unlock(&lock),
          "recursive ceiling ownership");
    check(!pthread_mutex_setprioceiling(&lock, 21, &value) && value == 20 &&
              !pthread_mutex_getprioceiling(&lock, &value) && value == 21 &&
              pthread_mutex_destroy(&lock) == EBUSY,
          "recursive ceiling update retains ownership");
    sched_param priority{};
    check(sched_getscheduler(0) == SCHED_OTHER && !sched_getparam(0, &priority) &&
              priority.sched_priority == 0,
          "ceiling preserves configured scheduling");
    pthread_attr_t competitor;
    priority.sched_priority = 12;
    check(!pthread_attr_init(&competitor) &&
              !pthread_attr_setinheritsched(&competitor, PTHREAD_EXPLICIT_SCHED) &&
              !pthread_attr_setschedpolicy(&competitor, SCHED_FIFO) &&
              !pthread_attr_setschedparam(&competitor, &priority),
          "medium competitor attributes");
    bool ran = false;
    pthread_t competing;
    check(!pthread_create(
              &competing, &competitor,
              [](void* pointer) -> void* {
                  __atomic_store_n(static_cast<bool*>(pointer), true, __ATOMIC_RELEASE);
                  return nullptr;
              },
              &ran),
          "medium competitor launch");
    sched_yield();
    check(!__atomic_load_n(&ran, __ATOMIC_ACQUIRE), "ceiling defeats priority inversion");
    check(!pthread_mutex_unlock(&lock) && !pthread_join(competing, nullptr) && ran &&
              !pthread_attr_destroy(&competitor),
          "ceiling withdrawal");
    check(!pthread_setaffinity_np(self, sizeof(previous), &previous), "restore test affinity");

    check(!pthread_mutex_setprioceiling(&lock, 6, &value) && value == 21 &&
              !pthread_mutex_getprioceiling(&lock, &value) && value == 6,
          "replace ceiling");
    priority.sched_priority = 12;
    check(!pthread_setschedparam(self, SCHED_FIFO, &priority) &&
              pthread_mutex_trylock(&lock) == EINVAL &&
              !pthread_mutex_setprioceiling(&lock, 14, &value) && value == 6 &&
              !pthread_mutex_lock(&lock) && !pthread_mutex_unlock(&lock),
          "base priority admission and ceiling update exemption");
    priority.sched_priority = 0;
    check(!pthread_setschedparam(self, SCHED_OTHER, &priority) && !pthread_mutex_destroy(&lock),
          "restore ordinary base policy");

    const int backing = shm_open("/pthread-ceiling-test", O_CREAT | O_EXCL | O_RDWR, 0600);
    check(backing >= 0 && !shm_unlink("/pthread-ceiling-test") && !ftruncate(backing, 4096),
          "create shared ceiling backing");
    auto* shared = static_cast<pthread_mutex_t*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, backing, 0));
    check(shared != MAP_FAILED && !close(backing) &&
              !pthread_mutexattr_settype(&attributes, PTHREAD_MUTEX_ERRORCHECK) &&
              !pthread_mutexattr_setpshared(&attributes, PTHREAD_PROCESS_SHARED) &&
              !pthread_mutexattr_setrobust(&attributes, PTHREAD_MUTEX_ROBUST) &&
              !pthread_mutex_init(shared, &attributes) && !pthread_mutexattr_destroy(&attributes),
          "shared robust ceiling initialization");
    check(!pthread_mutex_lock(shared) && pthread_mutex_lock(shared) == EDEADLK,
          "error-checking ceiling ownership");
    auto pid = fork();
    check(pid >= 0, "shared ceiling waiter fork");
    if (!pid) {
        timespec deadline{};
        check(!clock_gettime(CLOCK_MONOTONIC, &deadline), "shared ceiling time");
        deadline.tv_nsec += 3000000;
        if (deadline.tv_nsec >= 1000000000) {
            ++deadline.tv_sec;
            deadline.tv_nsec -= 1000000000;
        }
        check(pthread_mutex_trylock(shared) == EBUSY &&
                  pthread_mutex_clocklock(shared, CLOCK_MONOTONIC, &deadline) == ETIMEDOUT,
              "shared ceiling wait timeout");
        _exit(0);
    }
    int status;
    check(waitpid(pid, &status, 0) == pid && !status && !pthread_mutex_unlock(shared),
          "shared ceiling waiter retirement");

    pthread_condattr_t condattr;
    pthread_cond_t condition;
    const timespec past{};
    check(!pthread_condattr_init(&condattr) &&
              !pthread_condattr_setpshared(&condattr, PTHREAD_PROCESS_SHARED) &&
              !pthread_cond_init(&condition, &condattr) && !pthread_condattr_destroy(&condattr) &&
              !pthread_mutex_lock(shared) &&
              pthread_cond_clockwait(&condition, shared, CLOCK_MONOTONIC, &past) == ETIMEDOUT &&
              !pthread_mutex_unlock(shared) && !pthread_cond_destroy(&condition),
          "condition wait reacquires the ceiling");

    pid = fork();
    check(pid >= 0, "shared ceiling owner fork");
    if (!pid) {
        check(!pthread_mutex_lock(shared), "shared ceiling child owner");
        _exit(0);
    }
    check(waitpid(pid, &status, 0) == pid && !status && pthread_mutex_lock(shared) == EOWNERDEAD &&
              !pthread_mutex_consistent(shared) && !pthread_mutex_unlock(shared),
          "shared ceiling owner death and recovery");
    pid = fork();
    check(pid >= 0, "ceiling authority fork");
    if (!pid) {
        check(!setuid(1234) && pthread_mutex_trylock(shared) == EPERM,
              "unauthorized ceiling grant");
        _exit(0);
    }
    check(waitpid(pid, &status, 0) == pid && !status && !pthread_mutex_destroy(shared) &&
              !munmap(shared, 4096),
          "shared ceiling retirement");
    puts("userspace: pthread mutex ceilings and robust owner recovery passed");
}

void priority_inheritance() {
    if (sched_get_priority_max(SCHED_FIFO) < 0)
        return;
    check(sysconf(_SC_THREAD_PRIO_INHERIT) == 200809L &&
              sysconf(_SC_THREAD_ROBUST_PRIO_INHERIT) == 200809L,
          "inheritance feature queries");

    struct Chain {
        pthread_mutex_t low, middle;
        sem_t middle_ready, high_ready;
        bool competitor_ran = false;
    } chain{};

    pthread_mutexattr_t attribute;
    check(!pthread_mutexattr_init(&attribute) &&
              !pthread_mutexattr_setprotocol(&attribute, PTHREAD_PRIO_INHERIT) &&
              !pthread_mutex_init(&chain.low, &attribute) &&
              !pthread_mutex_init(&chain.middle, &attribute) &&
              !sem_init(&chain.middle_ready, 0, 0) && !sem_init(&chain.high_ready, 0, 0),
          "inheritance chain attributes");
    const auto self = pthread_self();
    cpu_set_t original{}, single{};
    check(!pthread_getaffinity_np(self, sizeof(original), &original) && original.__bits,
          "inheritance test affinity");
    single.__bits = original.__bits & -original.__bits;
    check(!pthread_setaffinity_np(self, sizeof(single), &single) && !pthread_mutex_lock(&chain.low),
          "single-CPU chain owner");

    pthread_attr_t fifo;
    check(!pthread_attr_init(&fifo) &&
              !pthread_attr_setinheritsched(&fifo, PTHREAD_EXPLICIT_SCHED) &&
              !pthread_attr_setschedpolicy(&fifo, SCHED_FIFO),
          "inheritance worker policy");
    auto start = [&](pthread_t& worker, int prio, void* (*entry)(void*)) {
        const sched_param parameters{prio};
        check(!pthread_attr_setschedparam(&fifo, &parameters) &&
                  !pthread_create(&worker, &fifo, entry, &chain),
              "launch inheritance worker");
    };
    pthread_t middle, high, competitor;
    start(middle, 2, [](void* argument) -> void* {
        auto& f = *static_cast<Chain*>(argument);
        check(!pthread_mutex_lock(&f.middle) && !sem_post(&f.middle_ready),
              "transitive owner holds second mutex");
        check(!pthread_mutex_lock(&f.low) && !pthread_mutex_unlock(&f.low) &&
                  !pthread_mutex_unlock(&f.middle),
              "transitive handoff");
        return nullptr;
    });
    check(!sem_wait(&chain.middle_ready), "middle started");
    check(pthread_mutex_lock(&chain.middle) == EDEADLK, "reject a cyclic inheritance edge");
    start(high, 30, [](void* argument) -> void* {
        auto& f = *static_cast<Chain*>(argument);
        check(!sem_post(&f.high_ready) && !pthread_mutex_lock(&f.middle) &&
                  !pthread_mutex_unlock(&f.middle),
              "donor acquires after handoff");
        return nullptr;
    });
    check(!sem_wait(&chain.high_ready), "donor started");
    start(competitor, 10, [](void* argument) -> void* {
        auto& f = *static_cast<Chain*>(argument);
        __atomic_store_n(&f.competitor_ran, true, __ATOMIC_RELEASE);
        return nullptr;
    });
    sched_yield();
    check(!__atomic_load_n(&chain.competitor_ran, __ATOMIC_ACQUIRE),
          "nested priority donation defeats medium competitor");
    check(!pthread_setschedprio(high, 5), "lower an already blocked donor");
    sched_yield();
    check(__atomic_load_n(&chain.competitor_ran, __ATOMIC_ACQUIRE),
          "live donor reprioritization updates both owners");
    check(!pthread_mutex_unlock(&chain.low) && !pthread_join(high, nullptr) &&
              !pthread_join(middle, nullptr) && !pthread_join(competitor, nullptr) &&
              !pthread_attr_destroy(&fifo) && !pthread_mutex_destroy(&chain.low) &&
              !pthread_mutex_destroy(&chain.middle) && !sem_destroy(&chain.middle_ready) &&
              !sem_destroy(&chain.high_ready) &&
              !pthread_setaffinity_np(self, sizeof(original), &original),
          "retire transitive inheritance state");

    const int fd = shm_open("/pthread-inheritance-test", O_CREAT | O_EXCL | O_RDWR, 0600);
    check(fd >= 0 && !shm_unlink("/pthread-inheritance-test") && !ftruncate(fd, 4096),
          "inheritance backing");
    auto* shared = static_cast<pthread_mutex_t*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    auto* alias = static_cast<pthread_mutex_t*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
    check(shared != MAP_FAILED && alias != MAP_FAILED && !close(fd) &&
              !pthread_mutexattr_setpshared(&attribute, PTHREAD_PROCESS_SHARED) &&
              !pthread_mutexattr_setrobust(&attribute, PTHREAD_MUTEX_ROBUST) &&
              !pthread_mutex_init(shared, &attribute) && !pthread_mutexattr_destroy(&attribute),
          "shared robust inheritance initialization");
    check(!pthread_mutex_lock(alias), "hold through second shared alias");
    auto pid = fork();
    check(pid >= 0, "fork inheritance waiter");
    if (!pid) {
        timespec deadline{};
        check(!clock_gettime(CLOCK_REALTIME, &deadline), "inheritance absolute clock");
        deadline.tv_nsec += 4000000;
        if (deadline.tv_nsec >= 1000000000) {
            ++deadline.tv_sec;
            deadline.tv_nsec -= 1000000000;
        }
        check(pthread_mutex_trylock(shared) == EBUSY &&
                  pthread_mutex_timedlock(shared, &deadline) == ETIMEDOUT,
              "shared alias waiter timeout");
        _exit(0);
    }
    int status;
    check(waitpid(pid, &status, 0) == pid && !status && !pthread_mutex_unlock(shared),
          "timed donation withdrawal and alias release");
    pid = fork();
    check(pid >= 0, "fork inheritance owner");
    if (!pid) {
        check(!setuid(1234) && !pthread_mutex_lock(shared), "unprivileged inheritance acquisition");
        _exit(0);
    }
    check(waitpid(pid, &status, 0) == pid && !status && pthread_mutex_lock(alias) == EOWNERDEAD &&
              !pthread_mutex_consistent(alias) && !pthread_mutex_unlock(shared) &&
              !pthread_mutex_destroy(alias) && !munmap(shared, 4096) && !munmap(alias, 4096),
          "robust inheritance recovery");
    puts("userspace: transitive pthread priority inheritance and withdrawal passed");
}

}

extern "C" void sync_tests() {
    const auto child = fork();
    check(child >= 0, "test fork");
    if (!child) {
        attributes();
        robust_mutexes();
        priority_ceilings();
        priority_inheritance();
        realtime_deadlines();
        barriers();
        condition_races();
        const auto usable = tunix_sync_usable_waits();
        for (int mode = TUNIX_SYNC_AUTO; mode <= TUNIX_SYNC_WAITPKG; ++mode) {
            if ((mode == TUNIX_SYNC_MWAITX && !(usable & TU_WAIT_MWAITX)) ||
                (mode == TUNIX_SYNC_WAITPKG && !(usable & TU_WAIT_WAITPKG))) {
                check(tunix_sync_set_wait(mode) == ENOTSUP, "unavailable backend rejection");
                continue;
            }
            suite(mode);
        }
        pthread_t extra[8];
        spawn(extra, 8, nested_once);
        join(extra, 8);
        check(outer_calls == 2 && inner_calls == 2, "nested initializer abandonment");
        check(!pthread_rwlock_wrlock(&rw) && pthread_rwlock_destroy(&rw) == EBUSY,
              "rw busy destruction");
        check(pthread_rwlock_wrlock(&rw) == EDEADLK && pthread_rwlock_rdlock(&rw) == EDEADLK,
              "writer recursive acquisition rejection");
        spawn(extra, 1, rw_foreign);
        join(extra, 1);
        check(!pthread_rwlock_unlock(&rw), "writer release after timeouts");
        tunix_sync_set_wait(TUNIX_SYNC_AUTO);
        check(!pthread_mutex_lock(&mutex) && !pthread_rwlock_wrlock(&rw), "AUTO lock holders");
        spawn(extra, 1, auto_lock_waits);
        join(extra, 1);
        check(!pthread_mutex_unlock(&mutex) && !pthread_rwlock_unlock(&rw), "AUTO lock release");
        tunix_sync_stats stats;
        tunix_sync_get_stats(&stats, 1);
        once = 0;
        for (unsigned i = 0; i < 1000; ++i) {
            check(!pthread_mutex_lock(&mutex) && !pthread_mutex_unlock(&mutex), "fast mutex");
            check(!pthread_rwlock_rdlock(&rw) && !pthread_rwlock_unlock(&rw), "fast rw");
            check(!pthread_once(&once, initialize), "fast once");
        }
        check(!sem_init(&go, 0, 1) && !sem_wait(&go) && !sem_post(&go), "fast semaphore");
        pthread_barrier_t singleton;
        check(!pthread_barrier_init(&singleton, nullptr, 1) &&
                  pthread_barrier_wait(&singleton) == PTHREAD_BARRIER_SERIAL_THREAD &&
                  !pthread_barrier_destroy(&singleton),
              "uncontended single-participant barrier");
        tunix_sync_get_stats(&stats, 0);
        check(!stats.waits && !stats.wakes && !stats.hardware_attempts && !stats.pauses,
              "uncontended paths have no waits/syscalls");
        check(!sem_destroy(&go) && !sem_init(&go, 0, SEM_VALUE_MAX), "semaphore maximum");
        check(sem_post(&go) == -1 && errno == EOVERFLOW, "semaphore overflow");
        check(!sem_destroy(&go) && !sem_init(&go, 0, 0) && !sem_init(&ready, 0, 0),
              "empty semaphore");
        const timespec expired{0, 0};
        check(sem_trywait(&go) == -1 && errno == EAGAIN, "empty trywait");
        tunix_sync_get_stats(&stats, 1);
        // No producer can satisfy this wait: observe AUTO selection without a
        // scheduling race, and retain the single-CPU and unavailable fallbacks.
        check(sem_clockwait(&go, CLOCK_MONOTONIC, &expired) == -1 && errno == ETIMEDOUT,
              "semaphore timeout");
        check_auto_wait(false);

        struct sigaction action = {};

        action.sa_handler = interrupted;
        check(!sigaction(SIGUSR1, &action, nullptr), "signal action");
        for (unsigned operation = 0; operation < 2; ++operation) {
            signal_tid = 0;
            signal_done = 0;
            pthread_t t;
            spawn(&t, 1, operation ? interrupt_condition : interrupt_sem);
            for (unsigned attempt = 0;
                 attempt < 200 && !__atomic_load_n(&signal_done, __ATOMIC_ACQUIRE); ++attempt) {
                const auto tid = __atomic_load_n(&signal_tid, __ATOMIC_ACQUIRE);
                if (tid)
                    tgkill(getpid(), tid, SIGUSR1);
                const timespec delay{0, 1000000};
                nanosleep(&delay, nullptr);
            }
            check(__atomic_load_n(&signal_done, __ATOMIC_ACQUIRE), "signal wait completion");
            join(&t, 1);
        }
        int tokens = -1;
        check(!sem_getvalue(&go, &tokens) && tokens == 0, "interrupt consumes no token");
        check(!sem_post(&go) && !sem_trywait(&go), "semaphore recovery after interruption");
        check(!sem_destroy(&go) && !sem_destroy(&ready), "signal semaphores destroy");
        check(!pthread_cond_destroy(&cond) && !pthread_mutex_destroy(&mutex) &&
                  !pthread_rwlock_destroy(&rw),
              "destroy idle objects");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "suite result");
    const char message[] = "userspace: pthread synchronization passed\n";
    write(1, message, sizeof(message) - 1);
}
#endif
