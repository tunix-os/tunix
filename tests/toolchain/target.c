// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <stdio.h>
#include <immintrin.h>
#include <string.h>

#if !defined(__tunix__) || defined(__linux__) || !defined(__AVX2__) || !defined(__SHSTK__) ||      \
    !defined(__ADX__)
#error unexpected compiler target or ISA profile
#endif

static int initialized;
static volatile int inputs[16] __attribute__((aligned(64)));

__attribute__((constructor)) static void initialize(void) {
    initialized = 17;
}

static int ordinary(void) {
    return initialized;
}

__attribute__((target("avx512f"))) static int wide(void) {
    __m512i v = _mm512_load_si512((const void*)inputs);
    return initialized + _mm512_reduce_add_epi32(v);
}

/* Exercise IFUNC before normal startup, without depending on libc state. */
static void* resolve(void) {
    unsigned a, b, c, d;
    __asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "0"(1), "2"(0));
    if (!(c & (1u << 27)))
        return ordinary;
    __asm__("xgetbv" : "=a"(a), "=d"(d) : "c"(0));
    if ((a & 0xe6) != 0xe6)
        return ordinary;
    __asm__("cpuid" : "=a"(a), "=b"(b), "=c"(c), "=d"(d) : "0"(7), "2"(0));
    return (b & (1u << 16)) ? wide : ordinary;
}

static int selected(void) __attribute__((ifunc("resolve")));

int main(void) {
    if (selected() != 17 || strcmp("tunix", "tunix") != 0)
        return 1;
    puts("GNU cross target passed");
    return 0;
}
