// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdlib.h>
#include <unistd.h>
#include <pwd.h>
#include <pthread.h>
#include <string.h>
#include <signal.h>
#include <fcntl.h>
#include <strings.h>
#include <sys/time.h>
#include <sys/select.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <poll.h>
#include <stdio.h>
#include <tunix/capability.h>
#include <wchar.h>
#include <math.h>
#include <grp.h>
#include <sys/utsname.h>
#include <sys/mman.h>
#include <sys/resource.h>
#include <signal.h>
#include <sys/statvfs.h>
#include <wctype.h>
#include <ctype.h>
#include <semaphore.h>

#if TUNIX_SELF_TESTS
namespace {
void check(bool okay, const char* label) {
    if (!okay) {
        constexpr char prefix[] = "libc POSIX: FAILED ";
        write(2, prefix, sizeof(prefix) - 1);
        write(2, label, strlen(label));
        write(2, "\n", 1);
        _exit(104);
    }
}

void waitid_checks() {
    int release[2];
    check(pipe(release) == 0, "waitid child gate");
    const pid_t child = fork();
    check(child >= 0, "waitid child");
    if (child == 0) {
        close(release[1]);
        char byte;
        ssize_t result;
        do {
            result = read(release[0], &byte, 1);
        } while (result < 0 && errno == EINTR);
        _exit(result == 1 && byte == 'x' ? 37 : 1);
    }
    close(release[0]);

    siginfo_t info{};
    info.si_pid = -1;
    check(waitid(P_PID, child, &info, WEXITED | WNOHANG) == 0 && !info.si_pid && !info.si_signo &&
              !info.si_code,
          "waitid nohang clears report");
    check(waitid(P_PID, child, &info, WNOWAIT) == -1 && errno == EINVAL,
          "waitid requires event types");
    check(waitid(P_PID, 0, &info, WEXITED) == -1 && errno == EINVAL, "waitid rejects zero PID");

    check(kill(child, SIGSTOP) == 0 && waitid(P_PGID, 0, &info, WSTOPPED | WNOWAIT) == 0 &&
              info.si_pid == child && info.si_signo == SIGCHLD && info.si_uid == getuid() &&
              info.si_code == CLD_STOPPED && info.si_status == SIGSTOP,
          "waitid observes stop in caller group");
    check(waitid(P_PID, child, reinterpret_cast<siginfo_t*>(1), WSTOPPED) == -1 && errno == EFAULT,
          "failed stop report copyout");
    int status = 0;
    check(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status) &&
              WSTOPSIG(status) == SIGSTOP,
          "waitpid consumes the same stop");
    check(waitid(P_PID, child, &info, WSTOPPED | WNOHANG) == 0 && !info.si_pid,
          "consumed stop is no longer pending");

    check(kill(child, SIGCONT) == 0 && waitid(P_PGID, getpgrp(), &info, WCONTINUED) == 0 &&
              info.si_pid == child && info.si_code == CLD_CONTINUED && info.si_status == SIGCONT,
          "waitid consumes continue in explicit group");
    check(write(release[1], "x", 1) == 1 && close(release[1]) == 0, "let waitid child exit");
    check(waitid(P_ALL, 0, &info, WEXITED | WNOWAIT) == 0 && info.si_pid == child &&
              info.si_code == CLD_EXITED && info.si_status == 37 &&
              waitid(P_PID, child, &info, WEXITED | WNOWAIT) == 0 && info.si_pid == child,
          "repeated non-consuming exit reports");
    check(waitid(P_PID, child, reinterpret_cast<siginfo_t*>(1), WEXITED) == -1 && errno == EFAULT,
          "failed exit report copyout");
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 37 &&
              waitid(P_PID, child, &info, WEXITED) == -1 && errno == ECHILD,
          "exit collected exactly once across wait APIs");

    const pid_t victim = fork();
    check(victim >= 0, "waitid killed child");
    if (!victim) {
        for (;;)
            pause();
    }
    check(kill(victim, SIGKILL) == 0 && waitid(P_PID, victim, &info, WEXITED) == 0 &&
              info.si_pid == victim && info.si_code == CLD_KILLED && info.si_status == SIGKILL,
          "waitid decodes signal death");
    puts("userspace: waitid selectors, job events and transactional WNOWAIT passed");
}

struct CancellationTest {
    pthread_mutex_t mutex{};
    pthread_cond_t condition{};
    sem_t gate{};
    pthread_t target{};
    int fd = -1;
    int ready = 0;
    int cleaned = 0;
};

void unlock_on_cancel(void* argument) {
    auto& test = *static_cast<CancellationTest*>(argument);
    test.cleaned = pthread_mutex_unlock(&test.mutex) == 0 ? 1 : -1;
}

void* cancel_condition(void* argument) {
    auto& test = *static_cast<CancellationTest*>(argument);
    check(pthread_mutex_lock(&test.mutex) == 0, "cancel worker locks condition mutex");
    pthread_cleanup_push(unlock_on_cancel, &test);
    check(sem_post(&test.gate) == 0, "cancel worker publishes condition wait");
    pthread_cond_wait(&test.condition, &test.mutex);
    pthread_cleanup_pop(1);
    return nullptr;
}

unsigned condition_handler_entered, condition_handler_release;

void hold_condition_waiter(int) {
    __atomic_store_n(&condition_handler_entered, 1u, __ATOMIC_RELEASE);
    while (!__atomic_load_n(&condition_handler_release, __ATOMIC_ACQUIRE))
        asm volatile("pause");
}

void* condition_peer(void* argument) {
    auto& test = *static_cast<CancellationTest*>(argument);
    check(!pthread_mutex_lock(&test.mutex) && !sem_post(&test.gate),
          "peer registers condition wait");
    timespec deadline;
    check(!clock_gettime(CLOCK_MONOTONIC, &deadline), "condition peer clock");
    deadline.tv_sec += 4;
    const auto result =
        pthread_cond_clockwait(&test.condition, &test.mutex, CLOCK_MONOTONIC, &deadline);
    check(!pthread_mutex_unlock(&test.mutex), "peer releases reacquired mutex");
    return reinterpret_cast<void*>(uintptr_t(result));
}

void cancellation_preserves_condition_signal(bool shared) {
    CancellationTest local;
    auto* test = &local;
    if (shared) {
        const int fd = shm_open("/cancel-condition", O_CREAT | O_EXCL | O_RDWR, 0600);
        check(fd >= 0 && !shm_unlink("/cancel-condition") && !ftruncate(fd, 4096),
              "shared condition backing");
        test = static_cast<CancellationTest*>(
            mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0));
        check(test != MAP_FAILED && !close(fd), "shared condition mapping");
        *test = {};
    }
    pthread_mutexattr_t mutex;
    pthread_condattr_t condition;
    const int scope = shared ? PTHREAD_PROCESS_SHARED : PTHREAD_PROCESS_PRIVATE;
    check(!pthread_mutexattr_init(&mutex) && !pthread_condattr_init(&condition) &&
              !pthread_mutexattr_settype(&mutex, PTHREAD_MUTEX_ERRORCHECK) &&
              !pthread_mutexattr_setpshared(&mutex, scope) &&
              !pthread_condattr_setpshared(&condition, scope) &&
              !pthread_mutex_init(&test->mutex, &mutex) &&
              !pthread_cond_init(&test->condition, &condition) &&
              !pthread_mutexattr_destroy(&mutex) && !pthread_condattr_destroy(&condition) &&
              !sem_init(&test->gate, 0, 0),
          "condition cancellation rendezvous fixture");
    struct sigaction action{}, saved;
    action.sa_handler = hold_condition_waiter;
    check(!sigaction(SIGUSR2, &action, &saved), "install condition rendezvous handler");
    __atomic_store_n(&condition_handler_entered, 0u, __ATOMIC_RELAXED);
    __atomic_store_n(&condition_handler_release, 0u, __ATOMIC_RELAXED);
    pthread_t victim, peer;
    check(!pthread_create(&victim, nullptr, cancel_condition, test) && !sem_wait(&test->gate) &&
              !pthread_mutex_lock(&test->mutex) && !pthread_mutex_unlock(&test->mutex) &&
              !pthread_create(&peer, nullptr, condition_peer, test) && !sem_wait(&test->gate) &&
              !pthread_mutex_lock(&test->mutex) && !pthread_kill(victim, SIGUSR2),
          "register both waiters and intercept the first");
    timespec now, end;
    check(!clock_gettime(CLOCK_MONOTONIC, &end), "condition race deadline");
    end.tv_sec += 2;
    while (!__atomic_load_n(&condition_handler_entered, __ATOMIC_ACQUIRE)) {
        check(!clock_gettime(CLOCK_MONOTONIC, &now) &&
                  (now.tv_sec < end.tv_sec ||
                   (now.tv_sec == end.tv_sec && now.tv_nsec < end.tv_nsec)),
              "first waiter reached signal handler");
        sched_yield();
    }
    // The first waiter still owns its registration while the handler runs.
    check(!pthread_cancel(victim) && !pthread_cond_signal(&test->condition),
          "cancel and signal before the first waiter resolves its wake");
    __atomic_store_n(&condition_handler_release, 1u, __ATOMIC_RELEASE);
    check(!pthread_mutex_unlock(&test->mutex), "release condition rendezvous mutex");
    void* canceled;
    void* notified;
    check(!pthread_join(victim, &canceled) && !pthread_join(peer, &notified) &&
              canceled == PTHREAD_CANCELED && !notified && test->cleaned == 1,
          "canceled condition waiter leaves the signal for its peer");
    check(!sigaction(SIGUSR2, &saved, nullptr) && !sem_destroy(&test->gate) &&
              !pthread_cond_destroy(&test->condition) && !pthread_mutex_destroy(&test->mutex),
          "retire condition rendezvous fixture");
    if (shared)
        check(!munmap(test, 4096), "release shared condition mapping");
}

void* cancel_join(void* argument) {
    auto& test = *static_cast<CancellationTest*>(argument);
    check(sem_post(&test.gate) == 0, "cancel worker publishes join");
    pthread_join(test.target, nullptr);
    return nullptr;
}

void current_mask(void* argument) {
    auto& test = *static_cast<CancellationTest*>(argument);
    sigset_t actual;
    test.cleaned =
        pthread_sigmask(SIG_SETMASK, nullptr, &actual) == 0 && !sigismember(&actual, SIGUSR1) ? 1
                                                                                              : -1;
}

void* cancel_poll(void* argument) {
    auto& test = *static_cast<CancellationTest*>(argument);
    sigset_t temporary;
    sigemptyset(&temporary);
    sigaddset(&temporary, SIGUSR1);
    pthread_cleanup_push(current_mask, &test);
    check(sem_post(&test.gate) == 0, "cancel worker publishes poll");
    ppoll(nullptr, 0, nullptr, &temporary);
    pthread_cleanup_pop(1);
    return nullptr;
}

void* cancel_read(void* argument) {
    auto& test = *static_cast<CancellationTest*>(argument);
    check(sem_post(&test.gate) == 0, "cancel worker publishes read");
    char byte;
    read(test.fd, &byte, 1);
    return nullptr;
}

void* cancel_disabled(void* argument) {
    auto& test = *static_cast<CancellationTest*>(argument);
    int previous;
    check(pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, &previous) == 0 &&
              previous == PTHREAD_CANCEL_ENABLE,
          "cancel starts enabled");
    __atomic_store_n(&test.ready, 1, __ATOMIC_RELEASE);
    check(sem_wait(&test.gate) == 0, "cancel disabled semaphore acquires token");
    pthread_testcancel();
    __atomic_store_n(&test.ready, 2, __ATOMIC_RELEASE);
    check(pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, &previous) == 0 &&
              previous == PTHREAD_CANCEL_DISABLE,
          "reenable deferred cancellation");
    pthread_testcancel();
    return nullptr;
}

void cancellation_checks() {
    CancellationTest test;
    pthread_mutexattr_t attributes;
    check(!pthread_mutexattr_init(&attributes) &&
              !pthread_mutexattr_settype(&attributes, PTHREAD_MUTEX_ERRORCHECK) &&
              !pthread_mutex_init(&test.mutex, &attributes) &&
              !pthread_mutexattr_destroy(&attributes) &&
              !pthread_cond_init(&test.condition, nullptr) && !sem_init(&test.gate, 0, 0),
          "cancel fixtures");
    const timespec settle{0, 5000000};
    auto cancel_worker = [&](void* (*body)(void*)) {
        pthread_t worker;
        void* result;
        check(!pthread_create(&worker, nullptr, body, &test) && !sem_wait(&test.gate) &&
                  !nanosleep(&settle, nullptr) && !pthread_cancel(worker) &&
                  !pthread_join(worker, &result) && result == PTHREAD_CANCELED,
              "cancel parked worker and collect PTHREAD_CANCELED");
    };
    cancel_worker(cancel_condition);
    check(test.cleaned == 1 && !pthread_mutex_trylock(&test.mutex) &&
              !pthread_mutex_unlock(&test.mutex),
          "condition cleanup owns reacquired mutex");
    cancellation_preserves_condition_signal(false);
    cancellation_preserves_condition_signal(true);
    test.cleaned = 0;
    cancel_worker(cancel_poll);
    check(test.cleaned == 1, "ppoll cancellation restores original mask");
    int stream[2];
    check(pipe(stream) == 0, "cancel pipe");
    test.fd = stream[0];
    cancel_worker(cancel_read);
    char byte;
    check(write(stream[1], "x", 1) == 1 && read(stream[0], &byte, 1) == 1 && byte == 'x' &&
              !close(stream[0]) && !close(stream[1]),
          "cancelled read releases the pipe without consuming later input");

    sem_t release;
    check(!sem_init(&release, 0, 0) && !pthread_create(
                                           &test.target, nullptr,
                                           [](void* argument) -> void* {
                                               check(!sem_wait(static_cast<sem_t*>(argument)),
                                                     "join fixture released");
                                               return nullptr;
                                           },
                                           &release),
          "create join target");
    cancel_worker(cancel_join);
    check(!sem_post(&release) && !pthread_join(test.target, nullptr) && !sem_destroy(&release),
          "cancelled join relinquishes claim");

    pthread_t worker;
    check(!pthread_create(&worker, nullptr, cancel_disabled, &test), "create disabled worker");
    while (!__atomic_load_n(&test.ready, __ATOMIC_ACQUIRE))
        sched_yield();
    void* result;
    check(!pthread_cancel(worker) && !sem_post(&test.gate) && !pthread_join(worker, &result) &&
              result == PTHREAD_CANCELED && test.ready == 2,
          "disabled cancellation stays pending until next checkpoint");
    check(!sem_destroy(&test.gate) && !pthread_cond_destroy(&test.condition) &&
              !pthread_mutex_destroy(&test.mutex),
          "cancel fixtures released");
    puts("userspace: deferred cancellation, cleanup, join, mask and pipe I/O passed");
}

struct AsyncCancellation {
    pthread_key_t key;
    unsigned ready = 0, release = 0, cleaned = 0, destroyed = 0;

    enum { running, disabled, deferred_again } mode;
};

void* cancel_async_worker(void* argument) {
    auto& test = *static_cast<AsyncCancellation*>(argument);
    int previous = -1;
    check(!pthread_setspecific(test.key, &test), "set cancellation key");
    pthread_cleanup_push([](void* pointer) { ++static_cast<AsyncCancellation*>(pointer)->cleaned; },
                         &test);
    if (test.mode == AsyncCancellation::disabled)
        check(!pthread_setcancelstate(PTHREAD_CANCEL_DISABLE, nullptr), "disable async delivery");
    check(!pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, &previous) &&
              previous == PTHREAD_CANCEL_DEFERRED,
          "enable asynchronous type");
    if (test.mode == AsyncCancellation::deferred_again)
        check(!pthread_setcanceltype(PTHREAD_CANCEL_DEFERRED, &previous) &&
                  previous == PTHREAD_CANCEL_ASYNCHRONOUS,
              "remove asynchronous entry");
    __atomic_store_n(&test.ready, 1u, __ATOMIC_RELEASE);
    // No syscall, signal or voluntary cancellation point in the running case.
    while (!__atomic_load_n(&test.release, __ATOMIC_ACQUIRE))
        asm volatile("pause");
    __atomic_store_n(&test.ready, 2u, __ATOMIC_RELEASE);
    if (test.mode == AsyncCancellation::disabled) {
        pthread_setcancelstate(PTHREAD_CANCEL_ENABLE, nullptr);
        check(false, "pending asynchronous request cancels at enable");
    }
    pthread_testcancel();
    pthread_cleanup_pop(0);
    return nullptr;
}

void asynchronous_cancellation_checks() {
    AsyncCancellation test{};
    check(!pthread_key_create(
              &test.key,
              [](void* pointer) { ++static_cast<AsyncCancellation*>(pointer)->destroyed; }),
          "create asynchronous cancellation key");
    for (unsigned attempt = 0; attempt < 3; ++attempt) {
        test.ready = test.release = 0;
        test.mode = static_cast<decltype(test.mode)>(attempt);
        pthread_t worker;
        check(!pthread_create(&worker, nullptr, cancel_async_worker, &test), "create async worker");
        while (!__atomic_load_n(&test.ready, __ATOMIC_ACQUIRE))
            sched_yield();
        check(!pthread_cancel(worker), "queue asynchronous cancellation");
        if (test.mode != AsyncCancellation::running)
            __atomic_store_n(&test.release, 1u, __ATOMIC_RELEASE);
        void* result;
        check(!pthread_join(worker, &result) && result == PTHREAD_CANCELED &&
                  test.cleaned == attempt + 1 && test.destroyed == attempt + 1,
              "async delivery runs cleanup and key destructor once");
        check(test.ready == (attempt ? 2u : 1u), "cancellation follows selected mode");
    }
    check(!pthread_key_delete(test.key), "delete asynchronous cancellation key");

    pthread_t self_canceling;
    check(!pthread_create(
              &self_canceling, nullptr,
              [](void*) -> void* {
                  const auto self = pthread_self();
                  check(!pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, nullptr),
                        "enable self-cancel");
                  pthread_cancel(self);
                  return nullptr;
              },
              nullptr),
          "create self-canceling thread");
    void* result;
    check(!pthread_join(self_canceling, &result) && result == PTHREAD_CANCELED,
          "pthread_cancel releases internal locks before self-delivery");

    const auto self = pthread_self();
    check(!pthread_setcanceltype(PTHREAD_CANCEL_ASYNCHRONOUS, nullptr), "arm across fork");
    const auto child = fork();
    if (!child) {
        pthread_cancel(self);
        _exit(98);
    }
    check(!pthread_setcanceltype(PTHREAD_CANCEL_DEFERRED, nullptr) && child > 0,
          "restore parent cancellation type");
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "fork child rearms the inherited cancellation type");
    puts("userspace: asynchronous cancellation, CET cleanup and pending enable passed");
}

struct EventWaitTest {
    int set;
    int result = 0;
    int error = 0;
    epoll_event event{};
};

void* wait_event(void* pointer) {
    auto& state = *static_cast<EventWaitTest*>(pointer);
    state.result = epoll_wait(state.set, &state.event, 1, 1000);
    state.error = errno;
    return nullptr;
}

void event_set_checks() {
    const int set = epoll_create1(EPOLL_CLOEXEC);
    check(set >= 0 && fcntl(set, F_GETFD) == FD_CLOEXEC, "event set creation");
    int pipes[384][2];
    epoll_event event{}, events[8];
    event.events = EPOLLIN;
    for (unsigned i = 0; i < sizeof(pipes) / sizeof(*pipes); ++i) {
        event.data.u64 = i;
        check(!pipe2(pipes[i], O_NONBLOCK | O_CLOEXEC) &&
                  !epoll_ctl(set, EPOLL_CTL_ADD, pipes[i][0], &event),
              "grow persistent event set");
    }
    check(epoll_wait(set, events, 8, 0) == 0, "quiet event set");
    const unsigned selected = 251;
    auto& pipe = pipes[selected];
    EventWaitTest waiting{set};
    pthread_t worker;
    const timespec brief{0, 5000000};
    check(!pthread_create(&worker, nullptr, wait_event, &waiting) && !nanosleep(&brief, nullptr) &&
              write(pipe[1], "x", 1) == 1 && !pthread_join(worker, nullptr) &&
              waiting.result == 1 && waiting.event.data.u64 == selected,
          "source wakes sleeping event waiter");
    check(epoll_wait(set, reinterpret_cast<epoll_event*>(1), 1, 0) == -1 && errno == EFAULT,
          "failed event copyout");
    check(epoll_wait(set, events, 8, 0) == 1 && events[0].data.u64 == selected &&
              events[0].events == EPOLLIN,
          "sparse readiness and copyout retry");
    event.data.u64 = 0xabc;
    check(!epoll_ctl(set, EPOLL_CTL_MOD, pipe[0], &event) && epoll_wait(set, events, 8, 0) == 1 &&
              events[0].data.u64 == 0xabc,
          "level readiness and update");
    const auto child = fork();
    check(child >= 0, "event-set fork");
    if (!child) {
        check(epoll_wait(set, events, 8, 0) == -1 && errno == EPERM,
              "child cannot observe parent's event set");
        pollfd inherited{set, POLLIN, 0};
        check(poll(&inherited, 1, 0) == 1 && inherited.revents == POLLNVAL,
              "outer poll preserves event set ownership");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && !status, "event-set child status");

    // Measure the sparse-ready case with the same live pipe in both APIs.
    pollfd scan[sizeof(pipes) / sizeof(*pipes)];
    for (unsigned i = 0; i < sizeof(scan) / sizeof(*scan); ++i)
        scan[i] = {pipes[i][0], POLLIN, 0};
    auto now = []() {
        timespec t;
        check(!clock_gettime(CLOCK_MONOTONIC, &t), "event benchmark clock");
        return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
    };
    constexpr unsigned iterations = 256;
    const auto begin = now();
    for (unsigned i = 0; i < iterations; ++i)
        check(epoll_wait(set, events, 8, 0) == 1, "persistent sparse wait");
    const auto persistent = (now() - begin) / iterations;
    const auto start = now();
    for (unsigned i = 0; i < iterations; ++i)
        check(poll(scan, sizeof(scan) / sizeof(*scan), 0) == 1, "poll sparse wait");
    const auto scanned = (now() - start) / iterations;
    printf("userspace: persistent readiness sparse wait ns/op=%llu poll=%llu\n",
           static_cast<unsigned long long>(persistent), static_cast<unsigned long long>(scanned));

    event.events |= EPOLLONESHOT;
    check(!epoll_ctl(set, EPOLL_CTL_MOD, pipe[0], &event) &&
              epoll_wait(set, reinterpret_cast<epoll_event*>(1), 8, 0) == -1 && errno == EFAULT &&
              epoll_wait(set, events, 8, 0) == 1 && epoll_wait(set, events, 8, 0) == 0,
          "one-shot copyout and retirement");
    check(!epoll_ctl(set, EPOLL_CTL_MOD, pipe[0], &event) && epoll_wait(set, events, 8, 0) == 1,
          "one-shot rearm");
    event.events = EPOLLIN | EPOLLET;
    check(!epoll_ctl(set, EPOLL_CTL_MOD, pipe[0], &event) && epoll_wait(set, events, 8, 0) == 1 &&
              epoll_wait(set, events, 8, 0) == 0,
          "edge registration and no level replay");
    check(write(pipe[1], "z", 1) == 1 && epoll_wait(set, events, 8, 0) == 1,
          "edge readiness after new data");
    event.events = EPOLLIN;
    check(!epoll_ctl(set, EPOLL_CTL_MOD, pipe[0], &event), "restore level-triggered readiness");
    check(!tunix_fd_rights_limit(pipe[0], TU_RIGHT_READ) && epoll_wait(set, events, 8, 0) == 0,
          "revocation withdraws queued readiness");
    check(epoll_ctl(set, EPOLL_CTL_ADD, pipe[0], &event) == -1 && errno == EPERM,
          "POLL authority required");
    check(dup2(pipes[0][0], pipe[0]) == pipe[0] && write(pipes[0][1], "y", 1) == 1 &&
              epoll_wait(set, events, 8, 0) == 1 && events[0].data.u64 == 0,
          "slot replacement cannot retarget a watch");
    check(!epoll_ctl(set, EPOLL_CTL_DEL, pipes[0][0], nullptr) &&
              epoll_wait(set, events, 8, 0) == 0,
          "event set deletion");
    for (auto& pair : pipes)
        check(!close(pair[0]) && !close(pair[1]), "retire watched pipes");
    int stream[2];
    event.events = EPOLLIN | EPOLLRDHUP | EPOLLET;
    check(!socketpair(AF_UNIX, SOCK_STREAM, 0, stream) &&
              !epoll_ctl(set, EPOLL_CTL_ADD, stream[1], &event) &&
              epoll_wait(set, events, 1, 0) == 0 && !shutdown(stream[0], SHUT_WR) &&
              epoll_wait(set, events, 1, 0) == 1 && events[0].events == (EPOLLIN | EPOLLRDHUP) &&
              write(stream[1], "r", 1) == 1 && !close(stream[0]) && !close(stream[1]),
          "edge-triggered read-half shutdown preserves replies");
    waiting = {set};
    check(!pthread_create(&worker, nullptr, wait_event, &waiting) && !nanosleep(&brief, nullptr) &&
              !close(set) && !pthread_join(worker, nullptr) && waiting.result == -1 &&
              waiting.error == EBADF,
          "set close wakes waiter");
}

void path_checks() {
    check(!access("/bin/init", F_OK | R_OK | X_OK), "executable access");
    check(access("/bin/init", W_OK) == -1 && errno == EROFS, "readonly access");
    check(!access("/dev/null", W_OK) && access("/dev/null", X_OK) == -1 && errno == EACCES,
          "device access and root execute rule");
    check(access("/absent", F_OK) == -1 && errno == ENOENT, "missing access path");
    check(access("/", 8) == -1 && errno == EINVAL &&
              access(reinterpret_cast<const char*>(uintptr_t(-1)), F_OK) == -1 && errno == EFAULT,
          "access validation");
    const int directory = open("/dev", O_RDONLY | O_DIRECTORY);
    check(directory >= 0 && !faccessat(directory, "null", R_OK | W_OK, AT_SYMLINK_NOFOLLOW),
          "relative access");
    check(faccessat(directory, "null", R_OK, 1) == -1 && errno == EINVAL, "access unknown flags");
    auto child = fork();
    check(child >= 0, "access credential fork");
    if (!child) {
        check(!setresuid(1000, 0, 0), "distinct real/effective IDs");
        check(access("/dev/console", R_OK) == -1 && errno == EACCES &&
                  !faccessat(directory, "console", R_OK, AT_EACCESS),
              "real denied/effective allowed");
        check(!setresuid(0, 1000, 0), "invert credentials");
        check(!access("/dev/console", R_OK) &&
                  faccessat(directory, "console", R_OK, AT_EACCESS) == -1 && errno == EACCES,
              "real allowed/effective denied");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && !status, "credential access child");
    child = fork();
    check(child >= 0, "access confinement fork");
    if (!child) {
        check(!tunix_cap_enter(), "enter capability mode");
        check(access("/dev/null", F_OK) == -1 && errno == EPERM &&
                  !faccessat(directory, "null", W_OK, 0),
              "ambient access blocked/delegated access allowed");
        check(faccessat(directory, "../bin/init", R_OK, 0) == -1 && errno == EPERM,
              "access parent escape rejected");
        check(!tunix_fd_rights_limit(directory, 0) && faccessat(directory, "null", F_OK, 0) == -1 &&
                  errno == EPERM,
              "access requires lookup authority");
        _exit(0);
    }
    check(waitpid(child, &status, 0) == child && !status && !close(directory),
          "confined access child");
    constexpr char marker[] = "userspace: libc path access/real IDs/confinement passed\n";
    write(1, marker, sizeof(marker) - 1);
}

void file_advice_checks() {
    const int file = open("/bin/init", O_RDONLY);
    check(file >= 0, "file advice descriptor");
    errno = 73;
    check(!posix_fadvise(file, 0, 0, POSIX_FADV_RANDOM) &&
              !posix_fadvise(file, 0, 0, POSIX_FADV_SEQUENTIAL) &&
              !posix_fadvise(file, 0, 0, POSIX_FADV_WILLNEED) && lseek(file, 0, SEEK_CUR) == 0 &&
              errno == 73,
          "file advice preserves file position and errno");
    check(posix_fadvise(file, -1, 0, POSIX_FADV_NORMAL) == EINVAL &&
              posix_fadvise(file, 0, -1, POSIX_FADV_NORMAL) == EINVAL &&
              posix_fadvise(file, 0, 0, -1) == EINVAL &&
              posix_fadvise(-1, 0, 0, POSIX_FADV_NORMAL) == EBADF && errno == 73,
          "invalid file advice returns errors directly");
    check(!tunix_fd_rights_limit(file, TU_RIGHT_STAT) &&
              posix_fadvise(file, 0, 0, POSIX_FADV_WILLNEED) == EPERM && !close(file),
          "prefetch respects read authority");
    int descriptors[2];
    check(!pipe(descriptors) &&
              posix_fadvise(descriptors[0], 0, 0, POSIX_FADV_SEQUENTIAL) == ESPIPE &&
              !close(descriptors[0]) && !close(descriptors[1]),
          "pipe rejects file advice");
    auto* mapping = static_cast<unsigned char*>(
        mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(mapping != MAP_FAILED && !munmap(mapping + 4096, 4096), "memory advice fixture");
    mapping[0] = 42;
    errno = 73;
    check(!posix_madvise(mapping, 4096, POSIX_MADV_WILLNEED) &&
              !posix_madvise(mapping, 1, POSIX_MADV_DONTNEED) && mapping[0] == 42 &&
              posix_madvise(mapping + 1, 1, POSIX_MADV_NORMAL) == EINVAL &&
              posix_madvise(mapping, 4097, POSIX_MADV_NORMAL) == ENOMEM && errno == 73 &&
              !munmap(mapping, 4096),
          "memory advice range validation and nondestructive DONTNEED");
    puts("userspace: POSIX file advice errors, offsets and authority passed");
}

volatile sig_atomic_t queued_handler_value;

void queued_handler(int signo, siginfo_t* info, void*) {
    queued_handler_value = signo == SIGRTMAX && info->si_signo == signo && info->si_code == SI_QUEUE
                               ? info->si_value.sival_int
                               : -1;
}

void queued_signal_checks() {
    sigset_t selected, previous, pending;
    sigemptyset(&selected);
    check(!sigaddset(&selected, SIGRTMIN) && !sigaddset(&selected, SIGRTMAX) &&
              !pthread_sigmask(SIG_BLOCK, &selected, &previous),
          "block two realtime signals");
    rlimit original;
    check(!getrlimit(RLIMIT_SIGPENDING, &original), "read queued-signal limit");
    auto limit = original;
    limit.rlim_cur = 3;
    check(!setrlimit(RLIMIT_SIGPENDING, &limit), "restrict queued-signal credits");
    const auto pid = getpid();
    check(!sigqueue(pid, SIGRTMAX, {.sival_int = 31}) &&
              !sigqueue(pid, SIGRTMIN, {.sival_int = 11}) &&
              !sigqueue(pid, SIGRTMIN, {.sival_int = 12}) &&
              sigqueue(pid, SIGRTMAX, {.sival_int = 32}) == -1 && errno == EAGAIN &&
              !sigpending(&pending) && sigismember(&pending, SIGRTMIN) == 1 &&
              sigismember(&pending, SIGRTMAX) == 1,
          "enqueue realtime payloads until real-UID credit fills");
    siginfo_t info{};
    check(sigwaitinfo(&selected, &info) == SIGRTMIN && info.si_code == SI_QUEUE &&
              info.si_pid == pid && info.si_uid == getuid() && info.si_value.sival_int == 11,
          "lowest realtime number and first queued payload");

    struct Legacy {
        tunix_siginfo info;
        uint64_t untouched;
    } legacy{{}, 0x2318fa3e6a9e8121};

    check(tunix_syscall6(TU_SIGTIMEDWAIT, uintptr_t(&selected), uintptr_t(&legacy.info), 0, 0, 0,
                         0) == SIGRTMIN &&
              uint32_t(legacy.info.address) == 12 && legacy.untouched == 0x2318fa3e6a9e8121,
          "same-number FIFO and exact legacy siginfo copyout");
    check(sigwaitinfo(&selected, &info) == SIGRTMAX && info.si_value.sival_int == 31,
          "delivery of last pending signal");
    check(!sigpending(&pending) && !(pending & selected), "realtime pending bits clear on drain");

    struct sigaction ignore{}, old{};
    ignore.sa_handler = SIG_IGN;
    check(!sigqueue(pid, SIGRTMAX, {.sival_int = 33}) && !sigaction(SIGRTMAX, &ignore, &old) &&
              !sigpending(&pending) && !sigismember(&pending, SIGRTMAX),
          "ignoring a signal retires its queue");
    check(!sigaction(SIGRTMAX, &old, nullptr), "restore realtime disposition");
    const auto child = fork();
    check(child >= 0, "fork queued-signal owner");
    if (!child) {
        for (int i = 1; i <= 3; ++i)
            check(!sigqueue(getpid(), SIGRTMAX, {.sival_int = i}), "queue in child");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status),
          "child exits with a full realtime queue");
    struct sigaction handling{};
    handling.sa_flags = SA_SIGINFO;
    handling.sa_sigaction = queued_handler;
    check(!sigaction(SIGRTMAX, &handling, &old) && !sigqueue(pid, SIGRTMAX, {.sival_int = 47}) &&
              !pthread_sigmask(SIG_SETMASK, &previous, nullptr) && queued_handler_value == 47 &&
              !sigaction(SIGRTMAX, &old, nullptr) && !setrlimit(RLIMIT_SIGPENDING, &original),
          "exit releases credits and SA_SIGINFO receives its payload");
    puts("userspace: realtime signal FIFO, quotas, retirement and siginfo passed");
}

void descriptor_limit_checks() {
    rlimit original;
    check(!getrlimit(RLIMIT_NOFILE, &original) && original.rlim_cur == 1024 &&
              original.rlim_max == 4096,
          "default soft and hard descriptor limits");
    const auto source = open("/dev/null", O_RDONLY);
    check(source >= 0, "descriptor limit source");
    const auto higher = fcntl(source, F_DUPFD, 80);
    const auto vacant = dup(source);
    check(higher >= 80 && vacant >= 0 && vacant < higher && !close(vacant),
          "reserve a hole below an existing descriptor");
    auto limit = original;
    limit.rlim_cur = uint64_t(vacant + 1);
    check(!setrlimit(RLIMIT_NOFILE, &limit) && sysconf(_SC_OPEN_MAX) == vacant + 1,
          "publish caller descriptor budget");
    int pair[]{-1, -1};
    check(pipe(pair) == -1 && errno == EMFILE && pair[0] == -1 && pair[1] == -1 &&
              dup(source) == vacant,
          "pair admission leaves its only free slot untouched");
    check(dup(source) == -1 && errno == EMFILE && fcntl(source, F_DUPFD, vacant + 1) == -1 &&
              errno == EINVAL && dup2(source, higher) == -1 && errno == EBADF &&
              dup2(higher, higher) == higher && fcntl(higher, F_GETFD) >= 0,
          "limit affects admission and preserves already-open high descriptors");
    const auto child = fork();
    check(child >= 0, "fork descriptor limit");
    if (!child) {
        rlimit inherited;
        check(!getrlimit(RLIMIT_NOFILE, &inherited) && inherited.rlim_cur == limit.rlim_cur,
              "descriptor budget inherited");
        inherited.rlim_cur = 0;
        check(!setrlimit(RLIMIT_NOFILE, &inherited) && dup(higher) == -1 && errno == EMFILE,
              "zero allocation budget");
        inherited.rlim_cur = inherited.rlim_max;
        check(!setuid(1234) && !setrlimit(RLIMIT_NOFILE, &inherited),
              "unprivileged caller raises soft descriptor limit");
        const auto large = fcntl(higher, F_DUPFD, 2048);
        check(large == 2048 && !close(large), "descriptor table grows beyond default soft limit");
        ++inherited.rlim_max;
        check(setrlimit(RLIMIT_NOFILE, &inherited) == -1 && errno == EPERM,
              "unprivileged caller cannot raise hard descriptor limit");
        _exit(0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status) &&
              sysconf(_SC_OPEN_MAX) == vacant + 1 && !setrlimit(RLIMIT_NOFILE, &original) &&
              !close(vacant) && !close(higher) && !close(source),
          "restore caller's independent descriptor budget");
    puts("userspace: RLIMIT_NOFILE caller admission and inherited descriptors passed");
}

void handler(int) {}

pid_t sleeper;
uint32_t finished;

void* interrupt_sleep(void*) {
    while (!__atomic_load_n(&finished, __ATOMIC_ACQUIRE)) {
        usleep(5000);
        tgkill(getpid(), sleeper, SIGUSR1);
    }
    return nullptr;
}

void* account_worker(void* other) {
    auto* account = getpwuid(0);
    check(account && account != other && !strcmp(account->pw_name, "root"), "thread-local account");
    account->pw_name[0] = 'X';
    check(getpwnam("root")->pw_name[0] == 'r', "fresh account contents");
    return nullptr;
}
}

namespace {
void future_stack_touch() __attribute__((noinline));

void future_stack_touch() {
    volatile char stack[512 * 1024];
    for (size_t at = 0; at < sizeof(stack); at += 4096)
        stack[at] = char(at >> 12);
}

struct FutureLockRace {
    pthread_barrier_t start;
    void* worker_address = MAP_FAILED;
    int worker_error = 0;
};

void* future_lock_racer(void* context) {
    auto& race = *static_cast<FutureLockRace*>(context);
    pthread_barrier_wait(&race.start);
    race.worker_address =
        mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    race.worker_error = errno;
    return nullptr;
}

void future_memory_locks(const rlimit& original) {
    const rlimit small{8192, original.rlim_max};
    check(!setrlimit(RLIMIT_MEMLOCK, &small), "limit future memory locks");
    static constexpr char name[] = "/memory-lock-test";
    const int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    check(fd >= 0 && !shm_unlink(name) && !ftruncate(fd, 4096), "future-locked shared object");
    check(!mlockall(MCL_FUTURE), "arm future locks without pinning current image");
    auto* anonymous =
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    auto* shared = mmap(nullptr, 4096, PROT_READ, MAP_SHARED, fd, 0);
    check(anonymous != MAP_FAILED && shared != MAP_FAILED &&
              mmap(nullptr, 4096, PROT_READ, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0) == MAP_FAILED &&
              errno == EAGAIN,
          "new anonymous and shared mappings consume the future budget");
    check(mlockall(MCL_CURRENT | MCL_FUTURE) == -1 && errno == ENOMEM &&
              mmap(nullptr, 4096, PROT_READ, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0) == MAP_FAILED &&
              errno == EAGAIN,
          "failed combined policy preserves future admission");
    check(!munmap(shared, 4096), "unmap a future-locked shared range");
    check(mmap(nullptr, 8192, PROT_READ, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EAGAIN,
          "future shared quota fails before publication");
    check(!munmap(anonymous, 4096), "unmap future anonymous memory");
    check(mmap(nullptr, 8192, PROT_READ, MAP_SHARED, fd, 0) == MAP_FAILED && errno == EAGAIN,
          "future shared population rolls back a mapping beyond EOF");
    shared = mmap(nullptr, 4096, PROT_READ, MAP_SHARED, fd, 0);
    check(shared != MAP_FAILED && !munmap(shared, 4096) && !close(fd),
          "rolled-back future mapping returns its charge");
    auto* inactive = static_cast<const char*>(
        mmap(nullptr, 8192, PROT_NONE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0));
    check(inactive != MAP_FAILED &&
              mmap(nullptr, 4096, PROT_READ, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0) == MAP_FAILED &&
              errno == EAGAIN && !mprotect(const_cast<char*>(inactive), 8192, PROT_READ) &&
              inactive[4096] == 0 && !munmap(const_cast<char*>(inactive), 8192),
          "future PROT_NONE reservations charge on admission and populate on access");
    const int image = open("/bin/init", O_RDONLY | TU_O_IMAGE_SOURCE);
    check(image >= 0, "future-locked executable source");
    auto* source = static_cast<char*>(mmap(nullptr, 4096, PROT_READ, MAP_PRIVATE, image, 0));
    check(source != MAP_FAILED && source[0] == '\x7f' && !munmap(source, 4096) && !close(image),
          "future memory policy admits an immutable image view");
    const pid_t child = fork();
    check(child >= 0, "fork future memory policy");
    if (!child) {
        auto* inherited = mmap(nullptr, 3 * 4096, PROT_READ, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
        _exit(inherited == MAP_FAILED ? 1 : 0);
    }
    int status;
    check(waitpid(child, &status, 0) == child && status == 0, "fork clears future policy");
    check(!munlockall(), "clear future policy");
    auto* plain = mmap(nullptr, 3 * 4096, PROT_READ, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    check(plain != MAP_FAILED && !munmap(plain, 3 * 4096), "new mappings after munlockall");

    FutureLockRace race{};
    pthread_t worker;
    check(!pthread_barrier_init(&race.start, nullptr, 2) &&
              !pthread_create(&worker, nullptr, future_lock_racer, &race),
          "future lock race setup");
    check(!mlockall(MCL_FUTURE), "arm shared-VM policy for concurrent admission");
    pthread_barrier_wait(&race.start);
    auto* ours = mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    const int our_error = errno;
    check(!pthread_join(worker, nullptr), "join future lock racer");
    check((ours == MAP_FAILED) != (race.worker_address == MAP_FAILED) &&
              (ours == MAP_FAILED ? our_error : race.worker_error) == EAGAIN,
          "concurrent future maps cannot double-spend the VM budget");
    check(!munmap(ours == MAP_FAILED ? race.worker_address : ours, 8192) && !munlockall() &&
              !pthread_barrier_destroy(&race.start),
          "future lock race cleanup");

    for (unsigned attempt = 0; attempt < 2; ++attempt) {
        const pid_t stack = fork();
        check(stack >= 0, "fork future stack growth test");
        if (!stack) {
            const rlimit limit{attempt ? 1024 * 1024ull : 8192ull, original.rlim_max};
            if (setrlimit(RLIMIT_MEMLOCK, &limit) || mlockall(MCL_FUTURE))
                _exit(2);
            future_stack_touch();
            const auto* extra =
                mmap(nullptr, 1024 * 1024, PROT_READ, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
            _exit(extra == MAP_FAILED && errno == EAGAIN ? 0 : 3);
        }
        check(waitpid(stack, &status, 0) == stack &&
                  (attempt ? status == 0 : WIFSIGNALED(status) && WTERMSIG(status) == SIGSEGV),
              "stack expansion honors the future residency budget");
    }
    check(!setrlimit(RLIMIT_MEMLOCK, &original), "restore future lock budget");
    puts("userspace: future memory locks, admission rollback and stack growth passed");
}
}

extern "C" void libc_posix_tests() {
    rlimit original{};
    check(!getrlimit(RLIMIT_MEMLOCK, &original) && original.rlim_max >= 8192,
          "memory lock resource limit");
    const rlimit reduced{8192, original.rlim_max};
    check(!setrlimit(RLIMIT_MEMLOCK, &reduced), "lower memory lock budget");
    auto* incomplete = static_cast<char*>(
        mmap(nullptr, 8192, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(incomplete != MAP_FAILED && !mprotect(incomplete + 4096, 4096, PROT_NONE) &&
              mlock(incomplete, 8192) == -1 && errno == ENOMEM,
          "failed population rolls back the entire lock request");
    auto* locked = static_cast<char*>(
        mmap(nullptr, 16384, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(locked != MAP_FAILED && !mlock(locked + 1, 4096) && !mlock(locked, 8192),
          "memory locking rounds and overlapping calls share charges");
    check(!munmap(incomplete, 8192), "retire mappings after a refused lock");
    check(mlock(locked + 8192, 1) == -1 && errno == ENOMEM,
          "memory lock budget applies to newly locked pages");
    const pid_t child = fork();
    check(child >= 0, "fork locked memory");
    if (!child)
        _exit(mlock(locked + 8192, 8192) ? 1 : 0);
    int child_status = 0;
    check(waitpid(child, &child_status, 0) == child && child_status == 0,
          "fork inherits the limit and has an independent lock census");
    check(!munlock(locked + 1, 1) && !mlock(locked + 8192, 1) && !munmap(locked + 4096, 4096) &&
              !mlock(locked + 12288, 1),
          "partial unlock and unmap return the residency charge");
    check(mlock(locked, 8192) == -1 && errno == ENOMEM && !munlockall() &&
              !mlock(locked + 8192, 8192),
          "holes and complete unlock");
    check(!munmap(locked, 4096) && !munmap(locked + 8192, 8192) &&
              !setrlimit(RLIMIT_MEMLOCK, &original),
          "memory lock quota cleanup");
    puts("userspace: memory locks, budget, split and fork passed");
    future_memory_locks(original);
    waitid_checks();
    cancellation_checks();
    asynchronous_cancellation_checks();
    file_advice_checks();
    queued_signal_checks();
    descriptor_limit_checks();
    event_set_checks();
    utsname identity;
    check(!uname(&identity) && !strcmp(identity.sysname, "Tunix") &&
              !strcmp(identity.machine, "x86_64"),
          "authoritative kernel identity");
    check(uname(nullptr) == -1 && errno == EFAULT, "identity checked copyout");
    struct statvfs filesystem;
    check(fstatvfs(-1, &filesystem) == -1 && errno == EBADF,
          "filesystem observation descriptor admission");
    check(statvfs("/bin/init", &filesystem) == -1 && errno == ENOTSUP,
          "unimplemented backend observation is explicit");
    check(sysconf(_SC_NPROCESSORS_ONLN) > 0 &&
              sysconf(_SC_NPROCESSORS_CONF) == sysconf(_SC_NPROCESSORS_ONLN),
          "admitted CPU count independent of clock qualification");
    mbstate_t conversion{};
    wchar_t wide[8];
    char narrow[8];
    check(mbsinit(&conversion) && mbrtowc(wide, "A", 0, &conversion) == size_t(-2) &&
              mbrtowc(wide, "A", 1, &conversion) == 1 && wide[0] == L'A',
          "restartable C-locale conversion");
    check(mbrtowc(wide, "\200", 1, &conversion) == size_t(-1) && errno == EILSEQ &&
              wcrtomb(narrow, wchar_t(0x100), &conversion) == size_t(-1) && errno == EILSEQ,
          "C-locale invalid sequences rejected");
    const char* text = "abc";
    check(mbsrtowcs(nullptr, &text, 0, &conversion) == 3 && !strcmp(text, "abc"),
          "wide sizing leaves source cursor");
    check(mbsrtowcs(wide, &text, 2, &conversion) == 2 && !strcmp(text, "c"),
          "bounded wide conversion cursor");
    check(mbsrtowcs(wide + 2, &text, 6, &conversion) == 1 && !text && !wcscmp(wide, L"abc"),
          "wide terminator closes cursor");
    check(wcstombs(narrow, wide, sizeof(narrow)) == 3 && !strcmp(narrow, "abc") &&
              wcswidth(wide, 8) == 3 && wcwidth(L'\n') == -1 && wcwidth(0) == 0,
          "wide roundtrip and C-locale width");
    check(isnan(NAN) && isinf(INFINITY) && signbit(-0.0) && fpclassify(0.0) == FP_ZERO &&
              !isunordered(1.0, 2.0) && isunordered(NAN, 1.0),
          "floating classification");
    check(isascii(127) && !isascii(-1) && !isascii(128) && toascii(0xff) == 127,
          "legacy ASCII range helpers");
    double integer;
    double (*split)(double, double*) = modf;
    check(split(-1.75, &integer) == -0.75 && integer == -1 && signbit(split(-2.0, &integer)) &&
              integer == -2 && signbit(split(-0.25, &integer)) && signbit(integer) &&
              integer == 0 && !split(INFINITY, &integer) && isinf(integer) &&
              isnan(split(NAN, &integer)) && isnan(integer),
          "fractional decomposition");
    check(iswalpha(L'A') && iswspace(L'\n') && !iswalpha(WEOF) && !iswprint(0x100) &&
              iswctype(L'7', wctype("digit")) && !wctype("unknown") &&
              towctrans(L'a', wctrans("toupper")) == L'A' && towlower(WEOF) == WEOF,
          "C-locale wide classification and named transforms");
    const long physical = sysconf(_SC_PHYS_PAGES), available = sysconf(_SC_AVPHYS_PAGES);
    check(physical > 0 && available >= 0 && available <= physical,
          "managed/free physical page observations");
    timeval wall;
    timespec before, after;
    check(!clock_gettime(CLOCK_REALTIME, &before) && !gettimeofday(&wall, nullptr) &&
              !clock_gettime(CLOCK_REALTIME, &after) && wall.tv_sec >= before.tv_sec &&
              wall.tv_sec <= after.tv_sec && wall.tv_usec >= 0 && wall.tv_usec < 1000000,
          "gettimeofday samples native wall clock");
    check(getdtablesize() == sysconf(_SC_OPEN_MAX) && abs(-7) == 7 && labs(-11) == 11 &&
              llabs(-13) == 13,
          "portable scalar interfaces");
    setpwent();
    check(getpwent() && !getpwent(), "bootstrap passwd enumeration");
    endpwent();
    check(!getpwent(), "passwd enumeration closure");
    setgrent();
    check(getgrent() && !getgrent(), "bootstrap group enumeration");
    endgrent();
    check(!getgrent(), "group enumeration closure");
    char tokenize[] = "a,,b";
    check(!strcmp(strtok(tokenize, ","), "a") && !strcmp(strtok(nullptr, ","), "b") &&
              !strtok(nullptr, ","),
          "thread-private legacy token cursor");
    check(getprogname() && *getprogname(), "program basename startup");
    static_assert(sizeof(timeval) == 16 && sizeof(time_t) == 8);
    path_checks();
    char* cwd = getcwd(nullptr, 0);
    check(cwd && !strcmp(cwd, "/"), "allocated cwd");
    free(cwd);
    check(!getcwd(nullptr, 1) && errno == ERANGE, "allocated cwd short buffer");

    char overlap[] = "abcdef";
    bcopy(overlap, overlap + 1, 5);
    check(!memcmp(overlap, "aabcde", 6), "bcopy overlap");
    bzero(overlap + 1, 4);
    check(overlap[0] == 'a' && overlap[1] == 0 && overlap[4] == 0 && overlap[5] == 'e',
          "bzero bounds");
    static_assert(SIGINT == TU_SIGINT && SIGCHLD == TU_SIGCHLD && SIGABRT == TU_SIGABRT);
    auto* account = getpwuid(0);
    const char* expected_shell = TUNIX_BASH ? "/bin/bash" : "/bin/sh";
    check(account && !strcmp(account->pw_name, "root") && !strcmp(account->pw_passwd, "!") &&
              !strcmp(account->pw_dir, "/") && !strcmp(account->pw_shell, expected_shell),
          "bootstrap account");
    passwd entry, *result = nullptr;
    char buffer[64];
    memset(buffer, 0x5a, sizeof(buffer));
    check(getpwuid_r(0, &entry, buffer, 1, &result) == ERANGE && !result && buffer[0] == 0x5a,
          "short account buffer");
    check(!getpwnam_r("root", &entry, buffer, sizeof(buffer), &result) && result == &entry &&
              entry.pw_name == buffer && entry.pw_uid == 0 && entry.pw_gid == 0,
          "reentrant account");
    check(!getpwuid_r(17, &entry, buffer, sizeof(buffer), &result) && !result &&
              !getpwnam("missing") && !getpwuid(17),
          "unknown account");
    pthread_t thread;
    check(!pthread_create(&thread, nullptr, account_worker, account) &&
              !pthread_join(thread, nullptr),
          "account worker");
    check(account->pw_name[0] == 'r', "independent account storage");

    char name[261];
    check(!ttyname_r(0, name, sizeof(name)) && !strcmp(name, "/dev/console") &&
              !strcmp(ttyname(1), name),
          "terminal name");
    check(ttyname_r(0, name, 1) == ERANGE && ttyname_r(-1, name, sizeof(name)) == EBADF,
          "terminal name errors");
    const int fd = open("/dev/null", O_RDONLY);
    check(fd >= 0 && ttyname_r(fd, name, sizeof(name)) == ENOTTY && !close(fd), "nonterminal");
    check(getpagesize() == 4096 && !sleep(0) && !usleep(0), "sleep and page size");

    struct sigaction action{};

    action.sa_handler = handler;
    check(!sigaction(SIGUSR1, &action, nullptr), "sleep handler");
    sleeper = gettid();
    check(!pthread_create(&thread, nullptr, interrupt_sleep, nullptr), "sleep interrupter");
    const auto remaining = sleep(1);
    __atomic_store_n(&finished, 1u, __ATOMIC_RELEASE);
    check(!pthread_join(thread, nullptr) && remaining == 1, "interrupted rounded sleep");
    action.sa_handler = SIG_DFL;
    check(!sigaction(SIGUSR1, &action, nullptr), "restore handler");
    for (unsigned mode = 0; mode < 2; ++mode) {
        const auto child = fork();
        check(child >= 0, "abort child");
        if (!child) {
            sigset_t mask;
            sigemptyset(&mask);
            sigaddset(&mask, SIGABRT);
            sigprocmask(SIG_BLOCK, &mask, nullptr);
            signal(SIGABRT, mode ? handler : SIG_IGN);
            abort();
        }
        int status;
        check(waitpid(child, &status, 0) == child && WIFSIGNALED(status) &&
                  WTERMSIG(status) == SIGABRT,
              "abort overrides blocked/ignored/returning handler");
    }
    constexpr char marker[] = "userspace: libc account/sleep/terminal/abort passed\n";
    write(1, marker, sizeof(marker) - 1);
}
#endif
