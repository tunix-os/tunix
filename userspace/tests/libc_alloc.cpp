// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#if TUNIX_SELF_TESTS
namespace {
void check(bool value, const char* label) {
    if (!value) {
        const char prefix[] = "libc allocation: FAILED ";
        write(2, prefix, sizeof(prefix) - 1);
        write(2, label, strlen(label));
        write(2, "\n", 1);
        _exit(96);
    }
}

struct Slot {
    unsigned char* pointer;
    size_t size;
    unsigned char pattern;
};

void verify(const Slot& slot) {
    for (size_t i = 0; i < slot.size; ++i) {
        check(slot.pointer[i] == slot.pattern, "allocation contents");
    }
}

uint32_t stop, ready;

void* churn(void* argument) {
    uintptr_t sequence = uintptr_t(argument) + 1;
    Slot slots[32]{};
    __atomic_add_fetch(&ready, 1u, __ATOMIC_RELEASE);
    do {
        for (auto& slot : slots) {
            verify(slot);
            free(slot.pointer);
            sequence = sequence * 6364136223846793005ull + 1;
            slot.size = (sequence >> 32) % 8192;
            slot.pattern = sequence >> 24;
            slot.pointer = static_cast<unsigned char*>(malloc(slot.size));
            check(slot.pointer && !(uintptr_t(slot.pointer) & 15), "aligned allocation");
            memset(slot.pointer, slot.pattern, slot.size);
        }
    } while (!__atomic_load_n(&stop, __ATOMIC_ACQUIRE));
    for (auto& slot : slots) {
        verify(slot);
        free(slot.pointer);
    }
    return nullptr;
}

void* release_other_thread(void* pointer) {
    auto* slot = static_cast<Slot*>(pointer);
    verify(*slot);
    free(slot->pointer);
    return nullptr;
}
}

extern "C" void libc_allocation_tests() {
    char* duplicate = strdup("native shell");
    check(duplicate && !strcmp(duplicate, "native shell"), "strdup");
    free(duplicate);
    const char bounded[] = {'a', 'b', 'c'};
    duplicate = strndup(bounded, sizeof(bounded));
    check(duplicate && !strcmp(duplicate, "abc"), "strndup without source NUL");
    free(duplicate);
    free(nullptr);
    auto* zero = malloc(0);
    check(zero != nullptr, "zero-sized allocation");
    free(zero);
    for (size_t size = 1; size <= 1024 * 1024; size *= 2) {
        Slot slot{static_cast<unsigned char*>(calloc(size, 1)), size, 0};
        check(slot.pointer, "calloc");
        verify(slot);
        slot.pattern = 0xa5;
        memset(slot.pointer, slot.pattern, size);
        auto* grown = static_cast<unsigned char*>(realloc(slot.pointer, size * 2 + 19));
        check(grown, "realloc grow");
        slot.pointer = grown;
        verify(slot);
        slot.pointer = static_cast<unsigned char*>(realloc(slot.pointer, size));
        check(slot.pointer, "realloc shrink");
        verify(slot);
        free(slot.pointer);
    }
    errno = 123;
    void* pointer = reinterpret_cast<void*>(uintptr_t(16));
    check(posix_memalign(&pointer, 3, 100) == EINVAL && uintptr_t(pointer) == 16 && errno == 123,
          "posix_memalign failure preserves output and errno");
    for (size_t alignment = sizeof(void*); alignment <= 65536; alignment *= 2) {
        errno = 123;
        check(!posix_memalign(&pointer, alignment, 12345) && errno == 123,
              "posix_memalign success");
        check(!(uintptr_t(pointer) & (alignment - 1)), "requested alignment");
        memset(pointer, 0x5a, 12345);
        free(pointer);
        check(errno == 123, "free preserves errno");
    }
    check(!aligned_alloc(0, 32) && errno == EINVAL, "zero alignment");
    check(!aligned_alloc(32, 33) && errno == EINVAL, "aligned_alloc size multiple");
    pointer = aligned_alloc(64, 128);
    check(pointer && !(uintptr_t(pointer) & 63), "aligned_alloc");
    free(pointer);
    volatile size_t huge = SIZE_MAX;
    check(!calloc(huge, 2) && errno == ENOMEM, "calloc overflow");
    pointer = malloc(64);
    check(pointer, "preserved allocation");
    memset(pointer, 0x12, 64);
    check(!reallocarray(pointer, huge, 2) && errno == ENOMEM, "reallocarray overflow");
    check(!realloc(pointer, huge) && errno == ENOMEM, "realloc overflow");
    verify({static_cast<unsigned char*>(pointer), 64, 0x12});
    check(!realloc(pointer, 0), "realloc zero frees");

    Slot transfer{static_cast<unsigned char*>(malloc(70000)), 70000, 0x47};
    check(transfer.pointer, "cross-thread allocation");
    memset(transfer.pointer, transfer.pattern, transfer.size);
    pthread_t other;
    check(!pthread_create(&other, nullptr, release_other_thread, &transfer), "release thread");
    check(!pthread_join(other, nullptr), "release join");

    pthread_t workers[4];
    for (unsigned i = 0; i < 4; ++i) {
        check(!pthread_create(&workers[i], nullptr, churn, reinterpret_cast<void*>(uintptr_t(i))),
              "churn thread");
    }
    while (__atomic_load_n(&ready, __ATOMIC_ACQUIRE) != 4) {
        sched_yield();
    }
    Slot inherited{static_cast<unsigned char*>(malloc(200000)), 200000, 0x31};
    check(inherited.pointer, "inherited allocation");
    memset(inherited.pointer, inherited.pattern, inherited.size);
    for (unsigned i = 0; i < 8; ++i) {
        const auto child = fork();
        check(child >= 0, "fork under allocation contention");
        if (!child) {
            verify(inherited);
            free(inherited.pointer);
            stop = 1;
            churn(nullptr);
            _exit(0);
        }
        int status;
        check(waitpid(child, &status, 0) == child && !status, "child allocator recovery");
        verify(inherited);
    }
    free(inherited.pointer);
    __atomic_store_n(&stop, 1u, __ATOMIC_RELEASE);
    for (auto worker : workers) {
        check(!pthread_join(worker, nullptr), "churn join");
    }
    const char marker[] = "userspace: libc allocation/fork passed\n";
    write(1, marker, sizeof(marker) - 1);
}
#endif
