// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#define TUNIX_MEMORY_TEST
#include "../userspace/libc/memory.cpp"
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <initializer_list>

uint64_t now() {
    timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}

int main() {
    auto* a = static_cast<Byte*>(aligned_alloc(4096, 8 * 1024 * 1024));
    auto* b = static_cast<Byte*>(aligned_alloc(4096, 8 * 1024 * 1024));
    if (!a || !b)
        return 1;
    fill_scalar(a, 3, 8 * 1024 * 1024);
    fill_scalar(b, 7, 8 * 1024 * 1024);
    const bool wide = __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") &&
                      __builtin_cpu_supports("avx512vl");

    struct Candidate {
        const char* name;
        void* (*fn)(void*, const void*, size_t);
    };

    Candidate candidates[]{{"scalar", copy_scalar},
                           {"avx2", copy_avx2},
                           {"rep", copy_rep},
                           {"avx512", copy_avx512},
                           {"streaming", copy_streaming}};
    puts("bytes,offset,candidate,ns_per_copy");
    for (size_t n : {16, 64, 256, 1024, 4096, 65536, 1048576, 4194304}) {
        for (size_t offset : {0, 1, 31}) {
            for (const auto& c : candidates) {
                if (c.fn == copy_avx512 && !wide)
                    continue;
                const size_t rounds = 64 * 1024 * 1024 / n + 1000;
                const auto start = now();
                for (size_t i = 0; i < rounds; ++i)
                    c.fn(b + offset, a + offset, n);
                const auto duration = now() - start;
                printf("%zu,%zu,%s,%.2f\n", n, offset, c.name, double(duration) / rounds);
            }
        }
    }
    free(a);
    free(b);
}
