// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// The caller stays outside the LTO link. Only the private copies of the
// algorithms see feedback and the installed libc remains unchanged.
#include <fnmatch.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static uint64_t now(void) {
    struct timespec t;
    if (clock_gettime(CLOCK_MONOTONIC, &t) != 0)
        abort();
    return t.tv_sec * 1000000000ULL + t.tv_nsec;
}

static int order(const void* a, const void* b) {
    uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
    return (x > y) - (x < y);
}

static int sort(char tag, int count, int mode, int n) {
    static const char* labels[] = {"permuted", "sorted", "reversed"};
    static uint64_t rows[32768];
    uint64_t total = 0;
    for (int repeat = 0; repeat < count; ++repeat) {
        // An odd multiplier permutes all keys modulo a power of two.
        for (int j = 0; j < n; ++j) {
            uint64_t v = mode == 0   ? (j * 287u + repeat * 411u) % n
                         : mode == 1 ? (uint64_t)j
                                     : (uint64_t)(n - j);
            rows[j] = v;
        }
        uint64_t start = now();
        qsort(rows, n, sizeof(*rows), order);
        total += now() - start;
        for (int j = 0; j < n; ++j)
            if (rows[j] != (uint64_t)(j + (mode == 2)))
                return 1;
    }
    printf("holdout %c %s %llu\n", tag, labels[mode], (unsigned long long)total);
    return 0;
}

static int names(char tag, unsigned count, int training) {
    const char* list[] = {"README.md", "script.c",         "main.o", "include/site.h",
                          "alpha.log", "0-archive.tar.xz", ".svn",   "a.C"};
    const char* a[] = {"*.[ch]", "*.o", "*.log", "*a*"};
    const char* b[] = {"R*[A-E]*.md", "*/*.h", "[0-9]*.tar.?z", "*.c"};
    const char** expressions = training ? a : b;
    unsigned hits = 0;
    uint64_t start = now();
    for (unsigned repeat = 0; repeat < count; ++repeat)
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 8; j++)
                hits += fnmatch(expressions[i], list[j], FNM_PATHNAME | FNM_PERIOD) == 0;
    uint64_t total = now() - start;
    printf("holdout %c names %llu\n", tag, (unsigned long long)total);
    return hits != (training ? 7 : 4) * count;
}

int main(int argc, char** argv) {
    if (argc != 2)
        return 1;
    char tag = argv[1][0];
    int training = tag == 't';
    for (int mode = 0; mode < 3; mode++)
        if (sort(tag, training ? 4 : 10, mode, training ? 8192 : 32768))
            return 1;
    return names(tag, training ? 5000 : 30000, training);
}
