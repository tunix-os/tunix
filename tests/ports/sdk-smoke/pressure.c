// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

/* Production page faults with a working set larger than the 256-MiB test VM. */
#include <tunix/process_info.h>
#include <tunix/sysctl.h>
#include <sys/mman.h>
#include <time.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <sys/wait.h>
#include <signal.h>
#include <pthread.h>
#include <stdlib.h>

#define PAGES (76800u)
#define CHECK(x)                                                                                   \
    do {                                                                                           \
        if (!(x)) {                                                                                \
            printf("SDK pressure failure at %d\n", __LINE__);                                      \
            return 73;                                                                             \
        }                                                                                          \
    } while (0)

static uint64_t control(const char* name, int write, uint64_t value, uint64_t* maximum) {
    struct tunix_sysctl_request r = {.version = TUNIX_SYSCTL_VERSION,
                                     .bytes = sizeof(r),
                                     .operation = write ? TU_SYSCTL_WRITE : TU_SYSCTL_READ,
                                     .value = value};
    strcpy(r.name, name);
    if (tunix_sysctl(&r))
        return UINT64_MAX;
    if (maximum)
        *maximum = r.maximum;
    return r.value;
}

static uint64_t ctl(const char* name, int write, uint64_t value) {
    return control(name, write, value, NULL);
}

static uint64_t nanoseconds(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static uint64_t pattern(unsigned page, unsigned word) {
    uint64_t value = UINT64_C(0x12345678ab000000) + page;
    if (page % 16)
        return value ^ (word % 13); /* LZ4, not repeated-word metadata. */
    value += (uint64_t)word * UINT64_C(0x9e3779b97f4a7c15);
    value = (value ^ (value >> 30)) * UINT64_C(0xbf58476d1ce4e5b9);
    value = (value ^ (value >> 27)) * UINT64_C(0x94d049bb133111eb);
    return value ^ (value >> 31); /* Incompressible minority must stay resident. */
}

struct reader {
    const uint64_t* data;
    unsigned first, end;
    pthread_barrier_t* start;
    int failed;
};

static void* verify(void* argument) {
    struct reader* reader = argument;
    pthread_barrier_wait(reader->start);
    for (unsigned page = reader->first; page < reader->end; ++page) {
        for (unsigned word = 0; word < 512; ++word) {
            if (reader->data[(size_t)page * 512 + word] != pattern(page, word)) {
                reader->failed = 1;
                return NULL;
            }
        }
    }
    return NULL;
}

int main(void) {
    const char* names[] = {"vm.compress.enabled", "vm.compress.workers", "vm.compress.age_ms",
                           "vm.compress.scan_pages", "vm.cache_free_pages"};
    const long online = sysconf(_SC_NPROCESSORS_ONLN);
    uint64_t maximum;
    CHECK(online >= 2 && online <= PAGES && control(names[1], 0, 0, &maximum) != UINT64_MAX &&
          maximum == (uint64_t)online);
    const unsigned count = (unsigned)online;
    uint64_t previous[5], settings[] = {1, count, 1, 4096, 8192};
    for (unsigned i = 0; i < 5; ++i) {
        previous[i] = ctl(names[i], 0, 0);
        CHECK(previous[i] != UINT64_MAX && ctl(names[i], 1, settings[i]) != UINT64_MAX);
    }
    const uint64_t before = ctl("vm.compress.pageouts", 0, 0), begin = nanoseconds();
    uint64_t* data =
        mmap(0, (size_t)PAGES * 4096, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    CHECK(data != MAP_FAILED);
    pthread_t* tasks = calloc(count, sizeof(*tasks));
    struct reader* readers = calloc(count, sizeof(*readers));
    pthread_barrier_t start;
    CHECK(tasks && readers && !pthread_barrier_init(&start, NULL, count + 1));
    for (unsigned i = 0; i < count; ++i) {
        readers[i] = (struct reader){data, i * PAGES / count, (i + 1) * PAGES / count, &start, 0};
        CHECK(!pthread_create(&tasks[i], NULL, verify, &readers[i]));
    }
    for (unsigned page = 0; page < PAGES; ++page) {
        for (unsigned word = 0; word < 512; ++word)
            data[(size_t)page * 512 + word] = pattern(page, word);
    }
    const uint64_t filled = nanoseconds();
    struct tunix_process_query_v4 q = {.version = 4, .bytes = sizeof(q), .pid = getpid()};
    CHECK(!tunix_process_query_v4(&q) && q.count == 1 &&
          (q.records[0].base.base.base.valid & TU_PROCESS_PAGED_VALID) && q.records[0].paged_bytes);
    CHECK(ctl("vm.compress.net_bytes", 0, 0) > 0);
    pthread_barrier_wait(&start);
    for (unsigned i = 0; i < count; ++i)
        CHECK(!pthread_join(tasks[i], NULL) && !readers[i].failed);
    CHECK(!pthread_barrier_destroy(&start));
    free(readers);
    free(tasks);
    printf(
        "SDK pressure roundtrip passed: readers=%u bytes=%llu pageouts=%llu paged=%llu fill_ns=%llu read_ns=%llu direct=%llu max_restore_ns=%llu\n",
        count, (unsigned long long)PAGES * 4096,
        (unsigned long long)(ctl("vm.compress.pageouts", 0, 0) - before),
        (unsigned long long)q.records[0].paged_bytes, (unsigned long long)(filled - begin),
        (unsigned long long)(nanoseconds() - filled),
        (unsigned long long)ctl("vm.compress.direct_progress", 0, 0),
        (unsigned long long)ctl("vm.compress.restore_max_ns", 0, 0));
    CHECK(!fflush(stdout));
    CHECK(!munmap(data, (size_t)PAGES * 4096));
    /* No pool admission: exhaustion must kill only the faulting child, with
       parent wait/teardown making progress and preserving existing pool copies. */
    const uint64_t cap = ctl("vm.compress.pool_bytes", 0, 0);
    CHECK(ctl("vm.compress.pool_bytes", 1, 0) == 0);
    puts("SDK pressure beginning pool-disabled OOM child");
    CHECK(!fflush(stdout));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        volatile unsigned char* doomed = mmap(0, (size_t)PAGES * 4096, PROT_READ | PROT_WRITE,
                                              MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
        if (doomed == MAP_FAILED)
            _exit(80);
        for (unsigned page = 0; page < PAGES; ++page)
            doomed[(size_t)page * 4096] = page;
        _exit(81);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) &&
          WTERMSIG(status) == SIGKILL);
    CHECK(ctl("vm.compress.pool_bytes", 1, cap) == cap);
    puts("SDK pressure bounded OOM child retirement passed");
    for (unsigned i = 0; i < 5; ++i)
        CHECK(ctl(names[i], 1, previous[i]) != UINT64_MAX);
    return 0;
}
