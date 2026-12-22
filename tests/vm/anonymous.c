/* Anonymous VM qualification. Counters include the entire guest, including
 * fork and teardown. Measure the data loop separately from serial output. */
#include <tunix/sysctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            fprintf(stderr, "VM benchmark failure at %d: %s (errno %d)\n", __LINE__, #expr,        \
                    errno);                                                                        \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

typedef unsigned long long U;

enum { page = 4096, span = 512 * page, bytes = 128 * 1024 * 1024, pages = bytes / page };

static U setting(const char* name, int write, U value) {
    struct tunix_sysctl_request r = {0};
    r.version = TUNIX_SYSCTL_VERSION;
    r.bytes = sizeof(r);
    r.operation = write ? TU_SYSCTL_WRITE : TU_SYSCTL_READ;
    strcpy(r.name, name);
    r.value = value;
    CHECK(tunix_sysctl(&r) == 0);
    return r.value;
}

static U now(void) {
    struct timespec ts;
    CHECK(clock_gettime(CLOCK_MONOTONIC, &ts) == 0);
    return ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

static int compare(const void* a, const void* b) {
    U x = *(const U*)a, y = *(const U*)b;
    return (x > y) - (x < y);
}

static void sample(unsigned trial, int sparse) {
    static U latency[pages];
    const size_t stride = sparse ? span : page;
    const size_t samples = bytes / stride;
    U faults = setting("vm.user_faults", 0, 0), zero = setting("vm.zero_pages", 0, 0);
    U tlbs = setting("vm.tlb_shootdowns", 0, 0), remote = setting("vm.tlb_targets", 0, 0);
    U available = setting("vm.free_2m_spans", 0, 0);
    U free_pages = setting("vm.free_pages", 0, 0);
    volatile unsigned char* p =
        mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(p != MAP_FAILED);
    U begin = now();
    for (size_t i = 0; i < samples; ++i) {
        U start = now();
        p[i * stride] = (unsigned char)(i + 1);
        latency[i] = now() - start;
    }
    U touch = now() - begin;
    U used = free_pages - setting("vm.free_pages", 0, 0);
    U spans = available - setting("vm.free_2m_spans", 0, 0);
    U sum = 0;
    begin = now();
    // The LCG visits all 2^n indices, in the same order for every variant.
    for (size_t n = 0, index = 0; n < 32 * samples; ++n) {
        index = (index * 1664525u + 1013904223u) & (samples - 1);
        sum += p[index * stride];
    }
    U walk = now() - begin;
    CHECK(sum == 32ull * (sparse ? (samples * (samples + 1) / 2) : (samples / 2 * 255)));
    begin = now();
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        for (size_t i = 0; i < bytes; i += span)
            p[i] = 0;
        _exit(0);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && status == 0);
    U cow = now() - begin;
    for (size_t i = 0; i < bytes; i += span)
        CHECK(p[i] == (unsigned char)(i / stride + 1));
    begin = now();
    CHECK(munmap((void*)p, bytes) == 0);
    U retire = now() - begin;
    faults = setting("vm.user_faults", 0, 0) - faults;
    zero = setting("vm.zero_pages", 0, 0) - zero;
    tlbs = setting("vm.tlb_shootdowns", 0, 0) - tlbs;
    remote = setting("vm.tlb_targets", 0, 0) - remote;
    qsort(latency, samples, sizeof(U), compare);
    printf("vm timing trial=%u sparse=%d touch_us=%llu p95_ns=%llu p99_ns=%llu max_ns=%llu "
           "walk_us=%llu fork_us=%llu retire_us=%llu faults=%llu zero=%llu used=%lld "
           "spans=%lld flush=%llu remote=%llu\n",
           trial, sparse, touch / 1000, latency[samples * 95 / 100], latency[samples * 99 / 100],
           latency[samples - 1], walk / 1000, cow / 1000, retire / 1000, faults, zero,
           (long long)used, (long long)spans, tlbs, remote);
    fflush(stdout);
}

int main(void) {
    for (unsigned i = 0; i < 5; ++i) {
        sample(i, 0);
        sample(i, 1);
    }
    puts("VM benchmark passed");
    return 0;
}
