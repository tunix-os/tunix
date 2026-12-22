// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/affinity.h>

namespace affinity_test {

// RDTSCP's AUX is initialized to the dense CPU index by the kernel. Sampling
// actual execution is essential: a successful mask read alone proves no move.
unsigned cpu() {
    unsigned low, high, auxiliary;
    asm volatile("rdtscp; lfence" : "=a"(low), "=d"(high), "=c"(auxiliary) : : "memory");
    return auxiliary;
}

long native(unsigned operation, tunix_thread_affinity& request) {
    return tunix_syscall6(TU_THREAD_AFFINITY, operation, uintptr_t(&request), 0, 0, 0, 0);
}

uint32_t ready, release;
cpu_set_t inherited;
unsigned observed;

void* worker(void*) {
    check(!pthread_getaffinity_np(pthread_self(), sizeof(inherited), &inherited),
          "worker inherited affinity query");
    __atomic_store_n(&ready, 1u, __ATOMIC_RELEASE);
    futex(&ready, TU_FUTEX_WAKE | TU_FUTEX_PRIVATE, 1, nullptr);
    while (!__atomic_load_n(&release, __ATOMIC_ACQUIRE))
        futex(&release, TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, 0, nullptr);
    observed = cpu();
    return nullptr;
}

void run() {
    cpu_set_t original{}, selected{}, actual{};
    const auto self = pthread_self();
    errno = EBUSY;
    check(!pthread_getaffinity_np(self, sizeof(original), &original) && errno == EBUSY,
          "affinity get preserves errno");
    check(CPU_COUNT(&original) > 0, "nonempty original affinity");
    check(pthread_setaffinity_np(self, sizeof(selected), &selected) == EINVAL,
          "empty affinity rejected");
    check(pthread_getaffinity_np(self, sizeof(actual) - 1, &actual) == EINVAL,
          "affinity ABI size checked");
    uint64_t wide[3]{UINT64_MAX, UINT64_MAX, UINT64_MAX};
    auto* wide_set = reinterpret_cast<cpu_set_t*>(wide);
    check(!pthread_getaffinity_np(self, sizeof(wide), wide_set) && wide[0] == original.__bits &&
              !wide[1] && !wide[2],
          "wide affinity GET clears excess caller words");
    check(!pthread_setaffinity_np(self, sizeof(wide), wide_set), "wide affinity SET round trip");
    CPU_SET(63, &selected); // The userspace regression guest has fewer than 64 CPUs.
    check(pthread_setaffinity_np(self, sizeof(selected), &selected) == EINVAL,
          "unavailable CPU rejected");
    CPU_ZERO(&selected);
    const unsigned first = unsigned(__builtin_ctzll(original.__bits));
    CPU_SET(first, &selected);
    check(!pthread_setaffinity_np(self, sizeof(selected), &selected), "pin calling thread");
    // Handoff can be deferred until a scheduler checkpoint, never stack movement.
    for (unsigned retry = 0; cpu() != first && retry < 1000; ++retry)
        sched_yield();
    check(cpu() == first, "calling thread executes on selected CPU");

    tunix_thread_affinity request{};
    check(!native(TU_AFFINITY_GET, request) && request.mask == selected.__bits &&
              (request.allowed & original.__bits) == original.__bits,
          "process ceiling separate from thread mask");
    tunix_clock_target identity{};
    check(!tunix_syscall6(TU_CLOCK_REFERENCE, TU_CLOCK_IDENTITY, uintptr_t(&identity), 0, 0, 0, 0),
          "capture native task identity");
    request = {};
    request.target = identity;
    ++request.target.thread_incarnation;
    check(native(TU_AFFINITY_GET, request) == -ESRCH, "stale task incarnation rejected");
    request.target = identity;
    ++request.target.process_generation;
    check(native(TU_AFFINITY_GET, request) == -ESRCH, "stale process generation rejected");
    request = {};
    request.target.tid = identity.tid;
    check(native(TU_AFFINITY_GET, request) == -EINVAL, "partial task identity rejected");
    check(tunix_syscall6(TU_THREAD_AFFINITY, TU_AFFINITY_SET, 1, 0, 0, 0, 0) == -EFAULT,
          "affinity invalid input pointer");
    auto* readonly = static_cast<tunix_thread_affinity*>(
        mmap(nullptr, 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(readonly != MAP_FAILED, "affinity request page");
    *readonly = {};
    readonly->mask = selected.__bits;
    check(!mprotect(readonly, 4096, PROT_READ) && !native(TU_AFFINITY_SET, *readonly),
          "affinity SET does not copy out after mutation");
    check(native(TU_AFFINITY_GET, *readonly) == -EFAULT, "affinity GET checks copyout");
    check(!munmap(readonly, 4096), "affinity request page release");

    const auto child = fork();
    check(child >= 0, "affinity fork");
    if (!child) {
        check(!pthread_getaffinity_np(pthread_self(), sizeof(actual), &actual) &&
                  CPU_EQUAL(&actual, &selected),
              "fork inherits affinity");
        request = {};
        request.target = identity;
        request.mask = original.__bits;
        check(native(TU_AFFINITY_SET, request) == -EPERM,
              "foreign process affinity denied even to root");
        check(!pthread_setaffinity_np(pthread_self(), sizeof(original), &original),
              "fork retains broader ceiling");
        check(!pthread_setaffinity_np(pthread_self(), sizeof(selected), &selected),
              "pin before exec");
        request = {};
        check(!native(TU_AFFINITY_GET, request), "capture pre-exec ceiling");
        char mask_text[24], ceiling_text[24];
        snprintf(mask_text, sizeof(mask_text), "%llu", (unsigned long long)selected.__bits);
        snprintf(ceiling_text, sizeof(ceiling_text), "%llu", (unsigned long long)request.allowed);
        char path[] = "/bin/child", mode[] = "thread-affinity";
        char* arguments[]{path, mode, mask_text, ceiling_text, nullptr};
        char* environment[]{nullptr};
        execve(path, arguments, environment);
        _exit(99);
    }
    int status;
    check(waitpid(child, &status, 0) == child && !status, "affinity child success");

    ready = release = 0;
    pthread_t target;
    check(!pthread_create(&target, nullptr, worker, nullptr), "create affinity worker");
    while (!__atomic_load_n(&ready, __ATOMIC_ACQUIRE))
        futex(&ready, TU_FUTEX_WAIT | TU_FUTEX_PRIVATE, 0, nullptr);
    check(CPU_EQUAL(&inherited, &selected), "pthread inherits creator mask");
    const unsigned last = 63u - unsigned(__builtin_clzll(original.__bits));
    CPU_ZERO(&selected);
    CPU_SET(last, &selected);
    check(!pthread_setaffinity_np(target, sizeof(selected), &selected), "move sleeping sibling");
    __atomic_store_n(&release, 1u, __ATOMIC_RELEASE);
    futex(&release, TU_FUTEX_WAKE | TU_FUTEX_PRIVATE, 1, nullptr);
    check(!pthread_join(target, nullptr) && observed == last, "sibling wakes on selected CPU");
    check(pthread_getaffinity_np(target, sizeof(actual), &actual) == ESRCH &&
              pthread_setaffinity_np(target, sizeof(selected), &selected) == ESRCH,
          "retired pthread identity rejected");
    check(!pthread_setaffinity_np(self, sizeof(original), &original), "restore affinity");
    puts("userspace: thread affinity identity, authority, inheritance and placement passed");
}

}
