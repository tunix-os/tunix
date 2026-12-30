// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Run the same wire operations on both guests. A roleless surface keeps
// output refresh, rendering and compositor placement out of these timings.
#define _GNU_SOURCE
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>
#include <wayland-client.h>
#ifdef __tunix__
#include <tunix.h>
#include <tunix/ipc.h>
#include <tunix/ipc_stats.h>
#endif

static struct wl_compositor* compositor;
static struct wl_shm* shm;

static void add(void* data, struct wl_registry* registry, uint32_t id, const char* iface,
                uint32_t version) {
    (void)data;
    (void)version;
    if (!strcmp(iface, wl_compositor_interface.name))
        compositor = wl_registry_bind(registry, id, &wl_compositor_interface, 1);
    if (!strcmp(iface, wl_shm_interface.name))
        shm = wl_registry_bind(registry, id, &wl_shm_interface, 1);
}

static void remove_global(void* data, struct wl_registry* registry, uint32_t id) {
    (void)data;
    (void)registry;
    (void)id;
}

static uint64_t ns(clockid_t clock) {
    struct timespec ts;
    if (clock_gettime(clock, &ts))
        exit(1);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

static int compare(const void* a, const void* b) {
    uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
    return (x > y) - (x < y);
}

#ifdef __tunix__
struct counters {
    struct tunix_ipc_stats ipc;
    struct tunix_wake_stats wakes;
    int dispatch;
};

// Diagnostic kernels only. Keep both samples outside the timed loop.
static int sample(struct counters* c) {
    if (tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_IPC_STATS, (uintptr_t)&c->ipc, 0, 0, 0, 0))
        return 0;
    // Scheduler time accounting is separately selectable with PERF_TESTS.
    c->dispatch =
        !tunix_syscall6(TU_ARCH_PRCTL, TU_ARCH_WAKE_STATS, (uintptr_t)&c->wakes, 0, 0, 0, 0);
    return 1;
}
#endif

enum operation { roundtrip, commit, descriptor };

static const char* names[] = {"sync", "commit", "descriptor"};

static int measure(struct wl_display* d, struct wl_surface* s, int fd, int bytes,
                   enum operation op) {
    enum { warmup = 128, count = 4096 };

    uint64_t elapsed[count], begin = 0, previous = 0, cpu = 0;
#ifdef __tunix__
    struct counters before, after;
    int profile = 0;
#endif
    for (int i = -warmup; i < count; ++i) {
        if (i == 0) {
#ifdef __tunix__
            profile = sample(&before);
#endif
            cpu = ns(CLOCK_THREAD_CPUTIME_ID);
            begin = previous = ns(CLOCK_MONOTONIC);
        }
        if (op == commit) {
            wl_surface_commit(s);
            // Mesa flushes the commit before the application requests sync.
            if (wl_display_flush(d) < 0)
                return 1;
        } else if (op == descriptor) {
            struct wl_shm_pool* pool = wl_shm_create_pool(shm, fd, bytes);
            if (!pool)
                return 1;
            wl_shm_pool_destroy(pool);
        }
        if (wl_display_roundtrip(d) < 0)
            return 1;
        if (i >= 0) {
            uint64_t now = ns(CLOCK_MONOTONIC);
            elapsed[i] = now - previous;
            previous = now;
        }
    }
    cpu = ns(CLOCK_THREAD_CPUTIME_ID) - cpu;
#ifdef __tunix__
    if (profile && sample(&after)) {
        printf("Wayland counters %s syscalls=%" PRIu64 " parks=%" PRIu64 " io=%" PRIu64
               " bindings=%" PRIu64 "\n",
               names[op], after.ipc.value[TU_IPC_ENTRIES] - before.ipc.value[TU_IPC_ENTRIES],
               after.ipc.value[TU_IPC_PARKS] - before.ipc.value[TU_IPC_PARKS],
               after.ipc.value[TU_IPC_IO] - before.ipc.value[TU_IPC_IO],
               after.ipc.value[TU_IPC_BINDINGS] - before.ipc.value[TU_IPC_BINDINGS]);
        if (before.dispatch && after.dispatch)
            printf("Wayland dispatch %s wakes=%" PRIu64 " wake_ns=%" PRIu64 "\n", names[op],
                   after.wakes.wake_samples - before.wakes.wake_samples,
                   after.wakes.wake_ns - before.wakes.wake_ns);
    }
#endif
    qsort(elapsed, count, sizeof(*elapsed), compare);
    printf("Wayland %s n=%d mean=%" PRIu64 " p50=%" PRIu64 " p95=%" PRIu64 " p99=%" PRIu64
           " cpu=%" PRIu64 " ns\n",
           names[op], count, (previous - begin) / count, elapsed[count / 2],
           elapsed[count * 95 / 100], elapsed[count * 99 / 100], cpu / count);
    return 0;
}

int main(void) {
    static const struct wl_registry_listener globals = {add, remove_global};
    struct wl_display* d = wl_display_connect(NULL);
    if (!d)
        return 1;
    struct wl_registry* registry = wl_display_get_registry(d);
    if (!registry || wl_registry_add_listener(registry, &globals, NULL) ||
        wl_display_roundtrip(d) < 0 || !shm || !compositor)
        return 1;
    struct wl_surface* s = wl_compositor_create_surface(compositor);
    int bytes = getpagesize();
#ifdef __tunix__
    int fd = tunix_shm_create(bytes, 0);
#else
    int fd = memfd_create("wayland-roundtrip", MFD_CLOEXEC);
    if (fd < 0 || ftruncate(fd, bytes))
        return 1;
#endif
    if (!s || fd < 0)
        return 1;
    int failed = measure(d, s, fd, bytes, roundtrip) || measure(d, s, fd, bytes, commit) ||
                 measure(d, s, fd, bytes, descriptor);
    close(fd);
    wl_surface_destroy(s);
    wl_compositor_destroy(compositor);
    wl_shm_destroy(shm);
    wl_registry_destroy(registry);
    wl_display_disconnect(d);
    return failed;
}
