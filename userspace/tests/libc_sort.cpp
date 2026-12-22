// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdlib.h>
#include <string.h>
#include <pthread.h>
#include <sys/mman.h>

#if TUNIX_SELF_TESTS
namespace {
void check(bool okay, const char* label) {
    if (!okay) {
        constexpr char prefix[] = "libc sort: FAILED ";
        write(2, prefix, sizeof(prefix) - 1);
        write(2, label, strlen(label));
        write(2, "\n", 1);
        _exit(103);
    }
}

int compare(const void* a, const void* b) {
    // Also usable for deliberately unaligned records.
    uint32_t x, y;
    memcpy(&x, a, sizeof(x));
    memcpy(&y, b, sizeof(y));
    return (x > y) - (x < y);
}

int descending(const void* a, const void* b, void* context) {
    check(context == reinterpret_cast<void*>(uintptr_t(123)), "context argument");
    return -compare(a, b);
}

void* run(void* argument) {
    uint32_t values[257];
    uint64_t state = uintptr_t(argument) + 1;
    for (unsigned round = 0; round < 100; ++round) {
        const size_t n = round * 17 % 258;
        uint64_t sum = 0;
        for (size_t i = 0; i < n; ++i) {
            state = state * 6364136223846793005ull + 1;
            values[i] = round % 3 ? state >> 32 : 17;
            sum += values[i];
        }
        qsort(values, n, sizeof(values[0]), compare);
        for (size_t i = 0; i < n; ++i) {
            check(!i || values[i - 1] <= values[i], "ascending order");
            check(bsearch(values + i, values, n, sizeof(values[0]), compare), "search present");
            sum -= values[i];
        }
        check(!sum, "preserve elements");
        qsort_r(values, n, sizeof(values[0]), descending, reinterpret_cast<void*>(uintptr_t(123)));
        for (size_t i = 1; i < n; ++i) {
            check(values[i - 1] >= values[i], "descending context order");
        }
        qsort(values, n, sizeof(values[0]), compare);
        qsort(values, n, sizeof(values[0]), compare);
    }
    return nullptr;
}
}

extern "C" void libc_sort_tests() {
    uint32_t empty = 0;
    qsort(&empty, 0, sizeof(empty), compare);
    check(!bsearch(&empty, &empty, 0, sizeof(empty), compare), "empty search");
    uint32_t items[] = {1, 3, 5};
    const uint32_t missing[] = {0, 2, 4, 6};
    for (auto key : missing) {
        check(!bsearch(&key, items, 3, sizeof(items[0]), compare), "absent search");
    }
    auto* pages = static_cast<unsigned char*>(
        mmap(nullptr, 3 * 4096, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    check(pages != MAP_FAILED && !mprotect(pages + 4096, 4096, PROT_READ | PROT_WRITE),
          "guarded records");
    // Odd and >256-byte strides exercise unaligned and chunked record cycles.
    const size_t widths[] = {5, 37, 257, 513};
    for (auto width : widths) {
        const size_t n = 4096 / width;
        auto* start = pages + 8192 - n * width;
        for (size_t i = 0; i < n; ++i) {
            const uint32_t key = n - i;
            memset(start + i * width, key % 251, width);
            memcpy(start + i * width, &key, sizeof(key));
        }
        qsort(start, n, width, compare);
        for (size_t i = 0; i < n; ++i) {
            uint32_t key;
            memcpy(&key, start + i * width, sizeof(key));
            check(key == i + 1, "guarded record order");
            for (size_t j = sizeof(key); j < width; ++j) {
                check(start[i * width + j] == key % 251, "record payload");
            }
        }
    }
    check(!munmap(pages, 3 * 4096), "release guards");
    pthread_t threads[4];
    for (unsigned i = 0; i < 4; ++i) {
        check(!pthread_create(&threads[i], nullptr, run, reinterpret_cast<void*>(uintptr_t(i))),
              "create sorter");
    }
    for (auto thread : threads) {
        check(!pthread_join(thread, nullptr), "join sorter");
    }
    constexpr char marker[] = "userspace: libc sorting/search passed\n";
    write(1, marker, sizeof(marker) - 1);
}
#endif
