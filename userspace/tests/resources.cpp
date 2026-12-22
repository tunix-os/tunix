// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <sys/resource.h>
#include <pthread.h>
#if TUNIX_SELF_TESTS
namespace {
void verify(bool value, unsigned line) {
    if (!value) {
        const char message[] = "resources: FAILED\n";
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
        _exit(93);
    }
}

#define check(...) verify(bool(__VA_ARGS__), __LINE__)
uint32_t release_gate, attempted;
pthread_t candidates[8];
int outcomes[8];

void* parked(void*) {
    while (!__atomic_load_n(&release_gate, __ATOMIC_ACQUIRE))
        futex(&release_gate, TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, 0, nullptr);
    return nullptr;
}

void* contender(void* arg) {
    const auto index = uintptr_t(arg);
    outcomes[index] = pthread_create(&candidates[index], nullptr, parked, nullptr);
    __atomic_add_fetch(&attempted, 1u, __ATOMIC_RELEASE);
    parked(nullptr);
    return nullptr;
}

void* empty(void*) {
    return nullptr;
}

void reap(pid_t child) {
    int status = -1;
    check(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
}

void limit(int resource, uint64_t soft, uint64_t hard = UINT64_MAX) {
    const rlimit value{soft, hard};
    check(setrlimit(resource, &value) == 0);
}

void process_limits() {
    rlimit value;
    check(getrlimit(-1, &value) == -1 && errno == EINVAL);
    check(getrlimit(RLIMIT_NPROC, reinterpret_cast<rlimit*>(1)) == -1 && errno == EFAULT);
    const rlimit invalid{2, 1};
    check(setrlimit(RLIMIT_NPROC, &invalid) == -1 && errno == EINVAL);
    // With one application thread, a cap of two allows only the helper. Failed
    // application creation must unwind that helper and every reservation.
    limit(RLIMIT_TUNIX_THREADS, 2);
    pthread_t thread;
    check(pthread_create(&thread, nullptr, empty, nullptr) == EAGAIN);
    tunix_task_usage before;
    check(!tunix_get_task_usage(&before) && before.process_tasks == 1);
    limit(RLIMIT_TUNIX_THREADS, UINT64_MAX);
    check(!pthread_create(&thread, nullptr, empty, nullptr) && !pthread_join(thread, nullptr));
    check(!tunix_get_task_usage(&before) && before.process_tasks == 2);
    limit(RLIMIT_TUNIX_TASK_BYTES, before.process_bytes);
    check(pthread_create(&thread, nullptr, empty, nullptr) == EAGAIN);
    limit(RLIMIT_TUNIX_TASK_BYTES, UINT64_MAX);
    pthread_t creators[8];
    for (unsigned i = 0; i < 8; ++i) {
        // Creators initially park, then race admission under a shared quota.
        check(!pthread_create(
            &creators[i], nullptr,
            [](void* p) -> void* {
                while (!__atomic_load_n(&attempted, __ATOMIC_ACQUIRE))
                    sched_yield();
                return contender(p);
            },
            reinterpret_cast<void*>(uintptr_t(i))));
    }
    limit(RLIMIT_TUNIX_THREADS, before.process_tasks + 9);
    __atomic_store_n(&attempted, 1u, __ATOMIC_RELEASE);
    while (__atomic_load_n(&attempted, __ATOMIC_ACQUIRE) != 9)
        sched_yield();
    unsigned admitted = 0;
    for (auto outcome : outcomes) {
        check(outcome == 0 || outcome == EAGAIN);
        admitted += outcome == 0;
    }
    check(admitted == 1);
    tunix_task_usage full;
    check(!tunix_get_task_usage(&full) && full.process_tasks == before.process_tasks + 9);
    __atomic_store_n(&release_gate, 1u, __ATOMIC_RELEASE);
    futex(&release_gate, TU_FUTEX_WAKE | TU_FUTEX_PRIVATE, INT32_MAX, nullptr);
    for (auto creator : creators)
        check(!pthread_join(creator, nullptr));
    for (unsigned i = 0; i < 8; ++i)
        if (!outcomes[i])
            check(!pthread_join(candidates[i], nullptr));
    check(!tunix_get_task_usage(&full) && full.process_tasks == before.process_tasks &&
          full.process_bytes == before.process_bytes && full.process_denied >= 9);
    limit(RLIMIT_TUNIX_THREADS, 3, 5);
    const auto inherited = fork();
    check(inherited >= 0);
    if (!inherited) {
        check(!getrlimit(RLIMIT_TUNIX_THREADS, &value) && value.rlim_cur == 3 &&
              value.rlim_max == 5);
        check(!setuid(19001));
        const rlimit raise{3, 6};
        check(setrlimit(RLIMIT_TUNIX_THREADS, &raise) == -1 && errno == EPERM);
        limit(RLIMIT_TUNIX_THREADS, 2, 4);
        _exit(0);
    }
    reap(inherited);
}

void uid_limits() {
    check(!setuid(19002));
    // Existing tasks retain their creation account. Fork gives the child a
    // fresh charge under the new real UID, which NPROC must count.
    const auto child = fork();
    check(child >= 0);
    if (!child) {
        tunix_task_usage usage;
        check(!tunix_get_task_usage(&usage) && usage.real_uid == 19002 && usage.uid_tasks == 1);
        limit(RLIMIT_NPROC, 1);
        check(fork() == -1 && errno == EAGAIN);
        pthread_t thread;
        check(pthread_create(&thread, nullptr, empty, nullptr) == EAGAIN);
        limit(RLIMIT_NPROC, 3);
        check(!pthread_create(&thread, nullptr, empty, nullptr) && !pthread_join(thread, nullptr));
        check(!tunix_get_task_usage(&usage) && usage.uid_tasks == 2);
        limit(RLIMIT_TUNIX_UID_TASK_BYTES, usage.uid_bytes);
        check(pthread_create(&thread, nullptr, empty, nullptr) == EAGAIN);
        _exit(0);
    }
    reap(child);
}

void uid_race() {
    check(!setuid(19003));
    limit(RLIMIT_NPROC, 36);
    int start[2], report[2], finish[2];
    check(!pipe(start) && !pipe(report) && !pipe(finish));
    pid_t children[32];
    for (unsigned i = 0; i < 32; ++i) {
        children[i] = fork();
        check(children[i] >= 0);
        if (!children[i]) {
            char byte;
            check(read(start[0], &byte, 1) == 1);
            const auto child = fork();
            check(child >= 0 || errno == EAGAIN);
            if (!child) {
                check(read(finish[0], &byte, 1) == 1);
                _exit(0);
            }
            byte = child > 0;
            check(write(report[1], &byte, 1) == 1);
            check(read(finish[0], &byte, 1) == 1);
            if (child > 0)
                reap(child);
            _exit(0);
        }
    }
    char bytes[36]{};
    check(write(start[1], bytes, 32) == 32);
    unsigned admitted = 0;
    for (unsigned i = 0; i < 32; ++i) {
        char byte;
        check(read(report[0], &byte, 1) == 1);
        admitted += byte;
    }
    tunix_task_usage usage;
    check(admitted == 4 && !tunix_get_task_usage(&usage) && usage.uid_tasks == 36);
    check(write(finish[1], bytes, 36) == 36);
    for (auto child : children)
        reap(child);
    check(!tunix_get_task_usage(&usage) && !usage.uid_tasks && !usage.uid_bytes);
    const int descriptors[] = {start[0], start[1], report[0], report[1], finish[0], finish[1]};
    for (auto fd : descriptors)
        check(!close(fd));
}

}

extern "C" void resource_tests() {
    auto child = fork();
    check(child >= 0);
    if (!child) {
        process_limits();
        _exit(0);
    }
    reap(child);
    child = fork();
    check(child >= 0);
    if (!child) {
        uid_limits();
        _exit(0);
    }
    reap(child);
    child = fork();
    check(child >= 0);
    if (!child) {
        uid_race();
        _exit(0);
    }
    reap(child);
    const char message[] = "userspace: resource quotas/inheritance/UID/recovery passed\n";
    write(1, message, sizeof(message) - 1);
}
#endif
