// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Use the same benchmark on Linux and Tunix. "unwatched" also runs on a
// pre-inotify Tunix kernel, with exactly the same binary and filesystem.
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            dprintf(2, "inotify failure at %d: %s (errno %d)\n", __LINE__, #expr, errno);          \
            _exit(1);                                                                              \
        }                                                                                          \
    } while (0)

enum { trials = 7, iterations = 30000, pairs = 4000, warmup = 64, samples = 1024 };

typedef unsigned long long ns_t;

static ns_t ns(void) {
    struct timespec t;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &t));
    return (ns_t)t.tv_sec * 1000000000 + t.tv_nsec;
}

static int ascending(const void* a, const void* b) {
    ns_t x = *(const ns_t*)a, y = *(const ns_t*)b;
    return (x > y) - (x < y);
}

static void report(const char* key, ns_t* times) {
    printf("inotify timing %s ns", key);
    for (int i = 0; i < trials; ++i)
        printf(" %llu", times[i]);
    qsort(times, trials, sizeof(*times), ascending);
    printf(" median=%llu\n", times[trials / 2]);
}

static void reads(int fd, const char* label) {
    ns_t times[trials];
    char c;
    for (int t = 0; t < trials; ++t) {
        ns_t begin = ns();
        for (int i = 0; i < iterations; ++i)
            CHECK(pread(fd, &c, 1, 0) == 1);
        times[t] = (ns() - begin) / iterations;
    }
    report(label, times);
}

static void opens(int queue) {
    // Every "hot" record has a 16-byte header and a 16-byte padded name.
    // Touch the destination first. Validate all records outside the timer.
    static _Alignas(struct inotify_event) unsigned char data[pairs * 2 * 32];
    ns_t times[trials], drain[trials];
    memset(data, 0xff, sizeof(data));
    int wd = -1;
    if (queue >= 0) {
        wd = inotify_add_watch(queue, ".", IN_OPEN | IN_CLOSE);
        CHECK(wd > 0);
    }
    for (int t = 0; t < trials; ++t) {
        ns_t begin = ns();
        for (int i = 0; i < pairs; ++i) {
            int f = open("hot", O_RDONLY);
            CHECK(f >= 0 && !close(f));
        }
        times[t] = (ns() - begin) / pairs;
        if (queue < 0)
            continue;
        int size;
        CHECK(!ioctl(queue, FIONREAD, &size) && size == (int)sizeof(data));
        begin = ns();
        size_t offset = 0;
        while (offset < sizeof(data)) {
            ssize_t n = read(queue, data + offset, sizeof(data) - offset);
            CHECK(n > 0);
            offset += n;
        }
        drain[t] = (ns() - begin) / (pairs * 2);
        for (unsigned i = 0; i < pairs * 2; i++) {
            const struct inotify_event* ev = (void*)(data + i * 32);
            CHECK(ev->wd == wd && ev->len == 16 && ev->cookie == 0);
            CHECK(ev->mask == (i % 2 ? IN_CLOSE_NOWRITE : IN_OPEN));
            CHECK(!memcmp(ev->name, "hot", 4));
        }
    }
    report(queue < 0 ? "open_close" : "open_close_watched", times);
    if (queue >= 0)
        report("drain_per_event", drain);
}

struct wake {
    int queue, wd, ack[2];
    ns_t send_time;
    ns_t latency[samples];
};

static void* receive(void* arg) {
    struct wake* w = arg;
    struct inotify_event ev;
    for (int i = 0; i < warmup + samples; ++i) {
        CHECK(write(w->ack[1], "x", 1) == 1);
        CHECK(read(w->queue, &ev, sizeof(ev)) == sizeof(ev));
        ns_t end = ns();
        CHECK(ev.wd == w->wd && ev.mask == IN_ACCESS);
        ns_t begin = __atomic_load_n(&w->send_time, __ATOMIC_ACQUIRE);
        CHECK(begin && end >= begin);
        if (i >= warmup)
            w->latency[i - warmup] = end - begin;
    }
    return NULL;
}

static void delivery(int fd) {
    static struct wake w;
    w.queue = inotify_init();
    CHECK(w.queue >= 0 && !pipe(w.ack));
    w.wd = inotify_add_watch(w.queue, "hot", IN_ACCESS);
    CHECK(w.wd > 0);
    pthread_t waiter;
    CHECK(!pthread_create(&waiter, NULL, receive, &w));
    for (int i = 0; i < warmup + samples; ++i) {
        char c;
        CHECK(read(w.ack[0], &c, 1) == 1);
        // Keep only one event in flight. The pacing delay before the timed
        // pread lets the other thread enter read, with no artificial pinning.
        usleep(200);
        __atomic_store_n(&w.send_time, ns(), __ATOMIC_RELEASE);
        CHECK(pread(fd, &c, 1, 0) == 1);
    }
    CHECK(!pthread_join(waiter, NULL));
    CHECK(!close(w.queue) && !close(w.ack[0]) && !close(w.ack[1]));
    qsort(w.latency, samples, sizeof(ns_t), ascending);
    printf("inotify timing pread_to_reader ns samples=%d p50=%llu p95=%llu p99=%llu max=%llu\n",
           samples, w.latency[samples / 2], w.latency[samples * 95 / 100],
           w.latency[samples * 99 / 100], w.latency[samples - 1]);
}

int main(int argc, char** argv) {
    CHECK(argc == 1 || (argc == 2 && !strcmp(argv[1], "unwatched")));
#ifdef __tunix__
    char path[] = "/tmp/inotify-bench-XXXXXX";
#else
    char path[] = "inotify-bench-XXXXXX";
#endif
    int original = open(".", O_RDONLY | O_DIRECTORY);
    CHECK(original >= 0 && mkdtemp(path) && !chdir(path) && !mkdir("sibling", 0700));
    int fd = open("hot", O_CREAT | O_RDWR, 0600);
    char c;
    CHECK(fd >= 0 && write(fd, "x", 1) == 1 && pread(fd, &c, 1, 0) == 1);
    reads(fd, "pread");
    opens(-1);
    if (argc == 1) {
        int queue = inotify_init1(IN_NONBLOCK);
        CHECK(queue >= 0);
        int other = inotify_add_watch(queue, "sibling", IN_CREATE | IN_MOVE | IN_DELETE);
        CHECK(other > 0);
        reads(fd, "pread_other_names");
        CHECK(inotify_add_watch(queue, "sibling", IN_ALL_EVENTS) == other);
        reads(fd, "pread_other_all");
        CHECK(!close(queue));
        queue = inotify_init1(IN_NONBLOCK);
        CHECK(queue >= 0);
        int wd = inotify_add_watch(queue, "hot", IN_ACCESS);
        CHECK(wd > 0);
        reads(fd, "pread_coalesced");
        struct inotify_event ev;
        CHECK(read(queue, &ev, sizeof(ev)) == sizeof(ev) && ev.wd == wd && ev.mask == IN_ACCESS);
        CHECK(read(queue, &ev, sizeof(ev)) < 0 && errno == EAGAIN);
        CHECK(!close(queue));
        queue = inotify_init1(IN_NONBLOCK);
        CHECK(queue >= 0);
        opens(queue);
        CHECK(!close(queue));
        delivery(fd);
    }
    CHECK(!close(fd) && !unlink("hot") && !rmdir("sibling"));
    CHECK(!fchdir(original) && !close(original) && !rmdir(path));
    puts("inotify benchmark passed");
    return 0;
}
