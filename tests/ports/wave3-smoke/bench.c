// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Identical single-process codec/timer workload for Tunix and the Linux host.
 * No filesystem I/O is timed; this isolates library CPU and timer-control cost. */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <signal.h>
#include <sys/time.h>
#include <unistd.h>
#include <zlib.h>
#include <bzlib.h>
#include <lzma.h>

#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            fprintf(stderr, "Wave3 benchmark failure line=%u: %s\n", __LINE__, #x);                \
            exit(73);                                                                              \
        }                                                                                          \
    } while (0)

static uint64_t now(void) {
    struct timespec t;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static volatile sig_atomic_t fired;

static void alarm_handler(int signal) {
    (void)signal;
    fired = 1;
}

int main(void) {
    enum { bytes = 8 * 1024 * 1024, capacity = bytes + bytes / 100 + 65536 };

    unsigned char *input = malloc(bytes), *encoded = malloc(capacity), *output = malloc(bytes);
    CHECK(input && encoded && output);
    /* Mix short matches with a changing word, without timing data generation. */
    uint32_t seed = 0x12345678;
    for (unsigned i = 0; i < bytes; ++i) {
        seed ^= seed << 13;
        seed ^= seed >> 17;
        seed ^= seed << 5;
        input[i] = i % 32 < 28 ? (unsigned char)(i % 251) : (unsigned char)seed;
    }
    printf("Wave3 benchmark versions: zlib=%s bzip2=%s xz=%s\n", zlibVersion(), BZ2_bzlibVersion(),
           lzma_version_string());
    for (unsigned codec = 0; codec < 3; ++codec) {
        uint64_t encode_ns = 0, decode_ns = 0;
        size_t packed = 0;
        for (unsigned turn = 0; turn < 4; ++turn) {
            uint64_t start = now();
            if (!codec) {
                uLongf size = capacity;
                CHECK(compress2(encoded, &size, input, bytes, 1) == Z_OK);
                packed = size;
            } else if (codec == 1) {
                unsigned size = capacity;
                CHECK(BZ2_bzBuffToBuffCompress((char*)encoded, &size, (char*)input, bytes, 1, 0,
                                               30) == BZ_OK);
                packed = size;
            } else {
                packed = 0;
                CHECK(lzma_easy_buffer_encode(1, LZMA_CHECK_CRC64, NULL, input, bytes, encoded,
                                              &packed, capacity) == LZMA_OK);
            }
            uint64_t middle = now();
            if (!codec) {
                uLongf size = bytes;
                CHECK(uncompress(output, &size, encoded, packed) == Z_OK && size == bytes);
            } else if (codec == 1) {
                unsigned size = bytes;
                CHECK(BZ2_bzBuffToBuffDecompress((char*)output, &size, (char*)encoded, packed, 0,
                                                 0) == BZ_OK &&
                      size == bytes);
            } else {
                uint64_t limit = 128u << 20;
                size_t in = 0, out = 0;
                CHECK(lzma_stream_buffer_decode(&limit, 0, NULL, encoded, &in, packed, output, &out,
                                                bytes) == LZMA_OK &&
                      in == packed && out == bytes);
            }
            uint64_t end = now();
            CHECK(!memcmp(input, output, bytes));
            // Discard one warm-up, then report three complete operations.
            if (turn) {
                encode_ns += middle - start;
                decode_ns += end - middle;
            }
        }
        printf(
            "Wave3 benchmark codec=%u bytes=%u packed=%zu encode_ns=%llu decode_ns=%llu iterations=3\n",
            codec, bytes, packed, (unsigned long long)encode_ns, (unsigned long long)decode_ns);
    }
    free(output);
    free(encoded);
    free(input);

    enum { iterations = 4096 };
    struct itimerval value = {{0, 0}, {60, 0}}, snapshot;
    uint64_t start = now();
    for (unsigned i = 0; i < iterations; ++i)
        CHECK(getpid() > 0);
    uint64_t baseline = now() - start;
    start = now();
    for (unsigned i = 0; i < iterations; ++i)
        CHECK(!getitimer(ITIMER_REAL, &snapshot));
    uint64_t query = now() - start;
    start = now();
    for (unsigned i = 0; i < iterations; ++i)
        CHECK(!setitimer(ITIMER_REAL, &value, NULL));
    uint64_t arm = now() - start;
    start = now();
    for (unsigned i = 0; i < iterations; ++i)
        alarm(0);
    uint64_t cancel = now() - start;
    start = now();
    for (unsigned i = 0; i < iterations; ++i) {
        CHECK(!setitimer(ITIMER_REAL, &value, NULL));
        CHECK(alarm(0) > 0);
    }
    uint64_t pair = now() - start;
    struct sigaction action;
    memset(&action, 0, sizeof(action));
    action.sa_handler = alarm_handler;
    CHECK(!sigaction(SIGALRM, &action, NULL));
    uint64_t total_late = 0, max_late = 0;
    for (unsigned i = 0; i < 32; ++i) {
        sigset_t blocked, old;
        sigemptyset(&blocked);
        sigaddset(&blocked, SIGALRM);
        CHECK(!sigprocmask(SIG_BLOCK, &blocked, &old));
        fired = 0;
        value.it_value.tv_sec = 0;
        value.it_value.tv_usec = 5000;
        start = now();
        CHECK(!setitimer(ITIMER_REAL, &value, NULL));
        while (!fired)
            sigsuspend(&old);
        uint64_t end = now();
        CHECK(!sigprocmask(SIG_SETMASK, &old, NULL) && end >= start + 5000000);
        uint64_t late = end - start - 5000000;
        total_late += late;
        if (late > max_late)
            max_late = late;
    }
    printf(
        "Wave3 benchmark timers: iterations=%u getpid_ns=%llu query_ns=%llu arm_replace_ns=%llu cancel_noop_ns=%llu arm_cancel_pair_ns=%llu late_mean_ns=%llu late_max_ns=%llu\n",
        iterations, (unsigned long long)(baseline / iterations),
        (unsigned long long)(query / iterations), (unsigned long long)(arm / iterations),
        (unsigned long long)(cancel / iterations), (unsigned long long)(pair / iterations),
        (unsigned long long)(total_late / 32), (unsigned long long)max_late);
    puts("Wave3 benchmark passed");
    return 0;
}
