// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <sys/resource.h>
#include <pthread.h>
#include <semaphore.h>
#include <tunix/sync.h>
#if TUNIX_SELF_TESTS
extern "C" void __tunix_thread_generation_boundary();

namespace {
void check(bool ok, unsigned line = __builtin_LINE()) {
    if (!ok) {
        const char message[] = "atfork: FAILED\n";
        write(2, message, sizeof(message) - 1);
        char digits[16];
        unsigned n = 0;
        do {
            digits[n++] = char('0' + line % 10);
            line /= 10;
        } while (line);
        while (n)
            write(2, &digits[--n], 1);
        write(2, "\n", 1);
        _exit(94);
    }
}

pthread_mutex_t application = PTHREAD_MUTEX_INITIALIZER;
__thread unsigned trace;
sigset_t original_mask;

void append(unsigned digit) {
    trace = trace * 10 + digit;
    sigset_t mask;
    check(!pthread_sigmask(SIG_SETMASK, nullptr, &mask) && mask == original_mask);
    pthread_key_t key;
    check(!pthread_key_create(&key, nullptr) && !pthread_key_delete(key));
}

void prepare_first() {
    append(1);
    check(!pthread_mutex_lock(&application));
}

void prepare_second() {
    append(2);
}

void parent_first() {
    append(3);
    check(!pthread_mutex_unlock(&application));
}

void parent_second() {
    append(4);
}

void child_first() {
    append(5);
    check(!pthread_mutex_unlock(&application));
}

void child_second() {
    append(6);
}

void noop() {}

void* result(void* p) {
    return p;
}

void reap(pid_t pid) {
    int status;
    check(waitpid(pid, &status, 0) == pid && status == 0);
}

void child_runtime() {
    check(trace == 2156);
    check(!atexit(noop));
    pthread_t t;
    void* value;
    check(!pthread_create(&t, nullptr, result, reinterpret_cast<void*>(71)));
    check(!pthread_join(t, &value) && value == reinterpret_cast<void*>(71));
}

sem_t entered, release;
pthread_once_t once;
unsigned once_calls;

void initialize() {
    ++once_calls;
    sem_post(&entered);
    sem_wait(&release);
}

void replacement() {
    ++once_calls;
}

void* do_once(void*) {
    check(!pthread_once(&once, initialize));
    return nullptr;
}

pid_t inside_child;

void fork_inside() {
    trace = 0;
    inside_child = fork();
    check(inside_child >= 0);
}

uint32_t stop, signal_count;
pid_t fork_tid;

void signal_handler(int) {
    __atomic_add_fetch(&signal_count, 1u, __ATOMIC_RELAXED);
}

void* churn(void*) {
    while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE)) {
        check(!tgkill(getpid(), fork_tid, SIGUSR1));
        pthread_key_t key;
        check(!pthread_key_create(&key, nullptr) && !pthread_key_delete(key));
        pthread_t t;
        int error = pthread_create(&t, nullptr, result, nullptr);
        if (!error)
            check(!pthread_join(t, nullptr));
        else
            check(error == EAGAIN);
    }
    return nullptr;
}

unsigned later_calls;
bool added;

void later() {
    ++later_calls;
}

void register_later() {
    if (!added) {
        check(!pthread_atfork(nullptr, later, later));
        added = true;
    }
}
}

extern "C" void atfork_tests() {
    const auto outer = fork();
    check(outer >= 0);
    if (outer) {
        reap(outer);
        const char message[] = "userspace: atfork ordering/ownership/once passed\n";
        write(1, message, sizeof(message) - 1);
        return;
    }
    struct sigaction action = {};
    action.sa_handler = signal_handler;
    action.sa_flags = SA_RESTART;
    check(!sigaction(SIGUSR1, &action, nullptr));
    sigset_t signal;
    sigemptyset(&signal);
    sigaddset(&signal, SIGUSR1);
    check(!pthread_sigmask(SIG_UNBLOCK, &signal, nullptr));
    check(!pthread_sigmask(SIG_SETMASK, nullptr, &original_mask));
    fork_tid = gettid();
    errno = 73;
    check(!pthread_atfork(prepare_first, parent_first, child_first) && errno == 73);
    check(!pthread_atfork(prepare_second, parent_second, child_second));
    pthread_t background;
    check(!pthread_create(&background, nullptr, churn, nullptr));
    for (unsigned i = 0; i < 12; ++i) {
        trace = 0;
        const auto pid = fork();
        check(pid >= 0);
        if (!pid) {
            child_runtime();
            if (i & 1) {
                check(!sem_init(&entered, 0, 0) && !sem_init(&release, 0, 0));
                pthread_t blocked;
                check(!pthread_create(&blocked, nullptr, do_once, nullptr));
                check(!sem_wait(&entered));
                char path[] = "/bin/child", argument[] = "test", environment[] = "TUNIX_TEST=1";
                char* argv[] = {path, argument, nullptr};
                char* envp[] = {environment, nullptr};
                execve(path, argv, envp);
                _exit(93);
            }
            exit(0); // Child atexit state must not retain a vanished lock owner.
        }
        check(trace == 2134);
        int status;
        check(waitpid(pid, &status, 0) == pid && WIFEXITED(status) &&
              WEXITSTATUS(status) == ((i & 1) ? 42 : 0));
    }
    __atomic_store_n(&stop, 1u, __ATOMIC_RELEASE);
    check(!pthread_join(background, nullptr));
    check(__atomic_load_n(&signal_count, __ATOMIC_RELAXED) != 0);
    check(!sem_init(&entered, 0, 0) && !sem_init(&release, 0, 0));
    check(!pthread_create(&background, nullptr, do_once, nullptr));
    check(!sem_wait(&entered));
    trace = 0;
    const auto child = fork();
    check(child >= 0);
    if (!child) {
        child_runtime();
        check(!pthread_once(&once, replacement) && once_calls == 2);
        _exit(0);
    }
    reap(child);
    check(!sem_post(&release) && !pthread_join(background, nullptr) && once_calls == 1);
    once = 0;
    check(!pthread_once(&once, fork_inside));
    if (!inside_child) {
        check(!pthread_once(&once, replacement) && once_calls == 1);
        _exit(0);
    }
    reap(inside_child);
    // Registrations made by a callback become visible on the next fork only.
    check(!pthread_atfork(register_later, nullptr, nullptr));
    for (unsigned i = 0; i < 2; ++i) {
        trace = 0;
        const auto pid = fork();
        check(pid >= 0);
        if (!pid) {
            check(later_calls == i);
            _exit(0);
        }
        check(later_calls == i);
        reap(pid);
    }
    // Exhaust the explicit creation-UID quota: parent callbacks must run on syscall failure,
    // release application/libc locks, and preserve the actual syscall errno.
    rlimit saved_limit;
    tunix_task_usage usage{};
    check(!getrlimit(RLIMIT_NPROC, &saved_limit) && !tunix_get_task_usage(&usage));
    const rlimit bounded{usage.uid_tasks + 64, saved_limit.rlim_max};
    check(!setrlimit(RLIMIT_NPROC, &bounded));
    pid_t children[128];
    unsigned count = 0;
    for (; count < 128; ++count) {
        trace = 0;
        auto pid = fork();
        if (!pid) {
            const timespec delay{5, 0};
            nanosleep(&delay, nullptr);
            _exit(0);
        }
        check(trace == 2134);
        if (pid < 0) {
            check(errno == EAGAIN || errno == ENOMEM);
            break;
        }
        children[count] = pid;
    }
    check(count > 32 && count < 128);
    for (unsigned i = 0; i < count; ++i)
        reap(children[i]);
    check(!setrlimit(RLIMIT_NPROC, &saved_limit));
    trace = 0;
    const auto boundary_child = fork();
    check(boundary_child >= 0);
    if (!boundary_child) {
        pthread_t t;
        check(!pthread_create(&t, nullptr, result, nullptr) && !pthread_join(t, nullptr));
        __tunix_thread_generation_boundary();
        check(!pthread_create(&t, nullptr, result, nullptr));
        check((t >> 20) == (UINT64_MAX >> 20));
        check(!pthread_join(t, nullptr));
        check(pthread_create(&t, nullptr, result, nullptr) == EAGAIN);
        pthread_key_t key;
        check(!pthread_key_create(&key, nullptr) &&
              key / PTHREAD_KEYS_MAX == UINT64_MAX / PTHREAD_KEYS_MAX);
        check(!pthread_key_delete(key) && pthread_key_create(&key, nullptr) == EAGAIN);
        _exit(0);
    }
    reap(boundary_child);
    tunix_thread_stats before{}, after{};
    check(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_THREAD_STATS, uintptr_t(&before), 0, 0, 0, 0));
    const timespec delay{0, 1000000};
    check(!nanosleep(&delay, nullptr));
    check(!tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_THREAD_STATS, uintptr_t(&after), 0, 0, 0, 0));
    check(after.version == 1 && after.bytes == sizeof(after) &&
          after.scheduled_ns >= before.scheduled_ns && after.dispatches > before.dispatches &&
          after.parks > before.parks && after.migrations >= before.migrations &&
          after.preemptions >= before.preemptions);
    check(tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_THREAD_STATS, 1, 0, 0, 0, 0) == -EFAULT);
    static unsigned grown_calls;
    auto count_call = +[] { ++grown_calls; };
    constexpr unsigned registrations = 192;
    for (unsigned i = 0; i < registrations; ++i)
        check(!pthread_atfork(count_call, count_call, count_call));
    const auto growing = fork();
    check(growing >= 0 && grown_calls == 2 * registrations);
    if (!growing)
        _exit(0);
    reap(growing);
    _exit(0);
}
#endif
