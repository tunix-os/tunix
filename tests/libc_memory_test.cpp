// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Exercise the production implementations directly, without replacing host libc.
#define TUNIX_MEMORY_TEST
#include "../userspace/libc/memory.cpp"
#include <cassert>
#include <initializer_list>
#include <cstring>
#include <sys/mman.h>
#include <cstdio>

int main() {
    if (!__builtin_cpu_supports("avx2") || !__builtin_cpu_supports("bmi"))
        return 77;
    const bool wide = __builtin_cpu_supports("avx512f") && __builtin_cpu_supports("avx512bw") &&
                      __builtin_cpu_supports("avx512vl");
    unsigned char a[1024], b[1024], expected[1024];
    for (unsigned offset = 0; offset < 64; ++offset) {
        for (unsigned n = 0; n <= 512; ++n) {
            for (unsigned i = 0; i < sizeof(a); ++i)
                a[i] = (i * 71 + 19) % 255 + 1;
            memset(b, 0, sizeof(b));
            memset(expected, 0, sizeof(expected));
            memcpy(expected + offset, a + 63 - offset, n);
            assert(copy_avx2(b + offset, a + 63 - offset, n) == b + offset);
            assert(!memcmp(b, expected, sizeof(b)));
            assert(!compare_avx2(b, expected, sizeof(b)));
            if (wide) {
                memset(b, 0, sizeof(b));
                copy_avx512(b + offset, a + 63 - offset, n);
                assert(!memcmp(b, expected, sizeof(b)));
            }
            fill_avx2(b + offset, 0xab, n);
            memset(expected + offset, 0xab, n);
            assert(!memcmp(b, expected, sizeof(b)));
            if (wide) {
                fill_avx512(b + offset, 0xab, n);
                assert(!memcmp(b, expected, sizeof(b)));
            }
            for (unsigned distance : {1u, 7u, 31u, 32u, 33u, 63u}) {
                memcpy(b, a, sizeof(a));
                memcpy(expected, a, sizeof(a));
                if (wide)
                    move_avx512(b + offset + distance, b + offset, n);
                else
                    move_avx2(b + offset + distance, b + offset, n);
                memmove(expected + offset + distance, expected + offset, n);
                assert(!memcmp(b, expected, sizeof(b)));
                move_avx2(b + offset, b + offset + distance, n);
                memmove(expected + offset, expected + offset + distance, n);
                assert(!memcmp(b, expected, sizeof(b)));
            }
            assert(find_avx2(a + offset, 173, n) == memchr(a + offset, 173, n));
        }
    }
    auto* map =
        static_cast<char*>(mmap(nullptr, 16384, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    assert(map != MAP_FAILED);
    assert(!mprotect(map + 4096, 8192, PROT_READ | PROT_WRITE));
    for (unsigned n = 0; n < 1024; ++n) {
        auto* s = map + 12288 - n - 1;
        memset(s, 'x', n);
        s[n] = 0;
        assert(strlen_avx2(s) == n);
        assert(find_avx2(s, 0, SIZE_MAX) == s + n);
        assert(length_avx2(s, n) == n);
        assert(length_avx2(s, n + 9) == n);
        assert(strchr_avx2(s, 0) == s + n);
        assert(strchr_avx2(s, 'z') == nullptr);
        assert(strrchr_avx2(s, 0) == s + n);
        assert(strrchr_avx2(s, 'x') == (n ? s + n - 1 : nullptr));
        assert(!strcmp_avx2(s, s));
        assert(!string_avx2(s, s, n));
        for (unsigned mismatch = 0; mismatch < n; mismatch += 17) {
            char other[1024];
            memcpy(other, s, n + 1);
            other[mismatch] = 'y';
            assert(strcmp_avx2(s, other) < 0);
            assert(string_avx2(s, other, mismatch) == 0);
            assert(compare_avx2(s, other, n) < 0);
        }
    }
    assert(!munmap(map, 16384));
    puts("libc memory: alignments, overlap, unsigned comparisons and guard pages passed");
}
