// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "xdg-shell-client.h"
#include "latency_load.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <termios.h>
#include <unistd.h>
#include <time.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#define CHECK(expression)                                                                          \
    do {                                                                                           \
        if (!(expression)) {                                                                       \
            fprintf(stderr, "Wayland scene check %d failed: %s (errno=%d)\n", __LINE__,            \
                    #expression, errno);                                                           \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

#define LATENCY_PROBE 1
#include "seat_events.h"
#include "window.h"

/* Immutable pre-painted buffers keep allocation and disk activity outside
 * the measured input path. The host matches each update by its RGB value. */
struct ClientTiming {
    uint64_t delivered, submitted;
};

struct KeySample {
    uint64_t arrived;
    uint32_t code, state;
};

struct KeySamples {
    struct KeySample* rows;
    size_t count, capacity;
};

static void record_key(void* opaque, uint32_t code, uint32_t state) {
    const uint64_t now = latency_clock(CLOCK_MONOTONIC);
    struct KeySamples* samples = opaque;
    // The terminal can grant focus before the shell's launching Enter is up.
    if (!samples->count && state == WL_KEYBOARD_KEY_STATE_RELEASED)
        return;
    CHECK(samples->count < samples->capacity);
    samples->rows[samples->count++] = (struct KeySample){now, code, state};
}

static void run_key_window(unsigned presses, const char* load, FILE* report) {
    struct KeySamples samples = {.capacity = (size_t)presses * 2};
    samples.rows = calloc(samples.capacity, sizeof(*samples.rows));
    CHECK(samples.rows);
    struct Window window = {.display = wl_display_connect(NULL)};
    CHECK(window.display);
    create_window(&window, 96, 64);
    xdg_toplevel_set_app_id(window.toplevel, "org.tunix.KeyLatency");
    window.width = 96;
    window.height = 64;
    const int fd = backing(&window, 0x402080u);
    struct wl_shm_pool* pool = wl_shm_create_pool(window.shm, fd, 96 * 64 * 4);
    struct wl_buffer* buffer =
        wl_shm_pool_create_buffer(pool, 0, 96, 64, 96 * 4, WL_SHM_FORMAT_XRGB8888);
    wl_shm_pool_destroy(pool);
    close(fd);
    wl_surface_attach(window.surface, buffer, 0, 0);
    wl_surface_damage(window.surface, 0, 0, 96, 64);
    wl_surface_commit(window.surface);
    while (!window.input.keyboard_focus)
        CHECK(wl_display_dispatch(window.display) >= 0);
    window.input.observe_key = record_key;
    window.input.key_context = &samples;
    puts("Key latency ready");
    CHECK(!fflush(stdout));
    // Keep the initial surface unchanged and retain the trace in RAM until
    // the last callback, so recording a sample never commits or logs a frame.
    while (samples.count < samples.capacity)
        CHECK(wl_display_dispatch(window.display) >= 0);
    window.input.observe_key = NULL;
    wl_buffer_destroy(buffer);
    destroy_window(&window);
    for (size_t i = 0; i < samples.count; ++i) {
        const struct KeySample* row = &samples.rows[i];
        fprintf(report, "KEYAPP %s %zu %u %u %llu\n", load, i + 1, row->code, row->state,
                (unsigned long long)row->arrived);
    }
    free(samples.rows);
}

static void run_latency_window(unsigned last, const char* app_id, FILE* report) {
    struct Window window = {.display = wl_display_connect(NULL)};
    CHECK(window.display);
    create_window(&window, 96, 64);
    if (app_id)
        xdg_toplevel_set_app_id(window.toplevel, app_id);
    window.width = 96;
    window.height = 64;

    enum { colors = 64 };
    struct wl_buffer* buffers[colors];
    const int bytes = window.width * window.height * 4;
    for (unsigned i = 0; i < colors; ++i) {
        int fd = backing(&window, 0x402080u + (i << 16));
        struct wl_shm_pool* pool = wl_shm_create_pool(window.shm, fd, bytes);
        buffers[i] = wl_shm_pool_create_buffer(pool, 0, window.width, window.height,
                                               window.width * 4, WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
        close(fd);
    }

    const bool profile = getenv("TUNIX_LATENCY_TRACE") != NULL;
    struct ClientTiming* timings = report ? calloc(last, sizeof(*timings)) : NULL;
    CHECK(!report || timings);
    struct timespec delivered = {0};
    unsigned sequence = 0;
    for (;;) {
        wl_surface_attach(window.surface, buffers[sequence % colors], 0, 0);
        wl_surface_damage(window.surface, 0, 0, window.width, window.height);
        wl_surface_commit(window.surface);
        if (timings && sequence) {
            // The marshalled commit can be flushed by the next dispatch.
            timings[sequence - 1] = (struct ClientTiming){
                (uint64_t)delivered.tv_sec * 1000000000 + delivered.tv_nsec,
                latency_clock(CLOCK_MONOTONIC),
            };
        }
        if (profile && sequence) {
            struct timespec submitted;
            clock_gettime(CLOCK_MONOTONIC, &submitted);
            char line[192];
            const int length =
                snprintf(line, sizeof(line), "CLIENT %u %llu %llu\n", sequence,
                         (unsigned long long)delivered.tv_sec * 1000000000 + delivered.tv_nsec,
                         (unsigned long long)submitted.tv_sec * 1000000000 + submitted.tv_nsec);
            if (length > 0 && (size_t)length < sizeof(line))
                CHECK(write(STDOUT_FILENO, line, (size_t)length) == length);
        }
        if (!sequence) {
            CHECK(wl_display_roundtrip(window.display) >= 0);
            puts("Wayland latency ready");
            fflush(stdout);
        }
        while (window.input.key_presses == sequence)
            CHECK(wl_display_dispatch(window.display) >= 0);
        if (profile || timings)
            clock_gettime(CLOCK_MONOTONIC, &delivered);
        sequence = window.input.key_presses;
        if (sequence > last)
            break;
    }
    destroy_window(&window);
    if (timings) {
        for (unsigned i = 0; i < last; ++i)
            fprintf(report, "W9CLIENT %s %u %llu %llu\n", app_id, i + 1,
                    (unsigned long long)timings[i].delivered,
                    (unsigned long long)timings[i].submitted);
        free(timings);
    }
}

static void run_latency_terminal(unsigned last, const char* app_id, FILE* report) {
    // Only the traced profile timestamps the PTY read. Defer file I/O
    // until the final color has been observed and the tty is restored.
    uint64_t* received = report ? calloc(last, sizeof(*received)) : NULL;
    CHECK(!report || received);
    struct termios saved;
    CHECK(!tcgetattr(STDIN_FILENO, &saved));
    struct termios raw = saved;
    raw.c_lflag &= ~(ICANON | ECHO);
    raw.c_cc[VMIN] = 1;
    raw.c_cc[VTIME] = 0;
    CHECK(!tcsetattr(STDIN_FILENO, TCSAFLUSH, &raw));
    fputs("\033[?1049h\033[?25l", stdout);
    bool complete = true;
    for (unsigned sequence = 0; sequence <= last; ++sequence) {
        printf("\033[3;4H\033[48;2;%u;32;128m            \033[0m", 64 + sequence % 64);
        if (fflush(stdout) || getchar() != 'a') {
            complete = false;
            break;
        }
        if (received && sequence < last)
            received[sequence] = latency_clock(CLOCK_MONOTONIC);
    }
    fputs("\033[?1049l\033[?25h", stdout);
    fflush(stdout);
    CHECK(!tcsetattr(STDIN_FILENO, TCSANOW, &saved));
    CHECK(complete);
    if (received) {
        for (unsigned i = 0; i < last; ++i)
            fprintf(report, "W9READ %s %u %llu\n", app_id, i + 1, (unsigned long long)received[i]);
        free(received);
    }
}

static void start_workers(pid_t* pids, size_t count) {
    int ready[2];
    CHECK(!pipe(ready));
    for (size_t i = 0; i < count; ++i) {
        pid_t pid = fork();
        CHECK(pid >= 0);
        if (!pid) {
            close(ready[0]);
            if (write(ready[1], "r", 1) != 1)
                _exit(1);
            close(ready[1]);
            // Saturate guest CPUs without introducing storage or RPC traffic.
            volatile uint64_t value = i + 1;
            for (;;)
                value = value * 6364136223846793005ull + 1;
        }
        pids[i] = pid;
    }
    close(ready[1]);
    for (size_t i = 0; i < count; ++i) {
        char byte;
        CHECK(read(ready[0], &byte, 1) == 1 && byte == 'r');
    }
    close(ready[0]);
}

/* Run a real application under the same measured CPU load as the probes. */
static int run_loaded_command(char* const args[]) {
    char* end;
    const unsigned long count = strtoul(args[0], &end, 10);
    CHECK(*args[0] && !*end && count <= SIZE_MAX / sizeof(struct LatencyWorker));
    struct LatencyWorker* load = calloc(count, sizeof(*load));
    CHECK(load || !count);
    for (size_t i = 0; i < count; ++i)
        CHECK(!latency_worker_start(&load[i], LOAD_CPU));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        execvp(args[1], args + 1);
        _exit(127);
    }
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    for (size_t i = 0; i < count; ++i) {
        struct LatencyWork work;
        CHECK(!latency_worker_stop(&load[i], &work));
        printf("P3WORK %zu %llu %llu %llu\n", i, (unsigned long long)work.elapsed_ns,
               (unsigned long long)work.cpu_ns, (unsigned long long)work.units);
    }
    free(load);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

int main(int argc, char** argv) {
    if (argc >= 4 && !strcmp(argv[1], "load"))
        return run_loaded_command(argv + 2);
    if (argc == 1) {
        run_latency_window(1064, NULL, NULL);
        return 0;
    }
    const bool keys = argc == 5 && !strcmp(argv[1], "keys");
    CHECK((argc == 4 || argc == 5) &&
          (keys || !strcmp(argv[1], "gui") || !strcmp(argv[1], "terminal")));
    char* end;
    unsigned long samples = strtoul(argv[2], &end, 10);
    CHECK(*argv[2] && !*end && samples && samples <= UINT32_MAX - 65);
    unsigned long workers = strtoul(argv[3], &end, 10);
    CHECK(*argv[3] && !*end && workers <= SIZE_MAX / sizeof(pid_t));
    if (argc == 5) {
        const char* name = argv[4];
        enum LoadKind kind = LOAD_CPU;
        if (!strcmp(name, "gpu"))
            kind = LOAD_GPU;
        else if (!strcmp(name, "render"))
            kind = LOAD_RENDER;
        else if (!strcmp(name, "io"))
            kind = LOAD_IO;
        else
            CHECK(!strcmp(name, "cpu") ||
                  (!workers && (!strcmp(name, "idle") || (keys && !strcmp(name, "glmark")))));
        const char* destination = getenv("LATENCY_REPORT");
        FILE* report = destination ? fopen(destination, "a") : stdout;
        CHECK(report);
        char id[48];
        snprintf(id, sizeof(id), "org.tunix.W9.%s-%s", argv[1], name);
        struct LatencyWorker* load = calloc(workers, sizeof(*load));
        CHECK(load || !workers);
        for (size_t i = 0; i < workers; ++i)
            CHECK(!latency_worker_start(&load[i], kind));
        if (keys)
            run_key_window(samples + 64, name, report);
        else if (!strcmp(argv[1], "terminal"))
            run_latency_terminal(samples + 64, id, getenv("LATENCY_GUEST_TRACE") ? report : NULL);
        else
            run_latency_window(samples + 64, id, getenv("LATENCY_GUEST_TRACE") ? report : NULL);
        for (size_t i = 0; i < workers; ++i) {
            struct LatencyWork work;
            CHECK(!latency_worker_stop(&load[i], &work));
            fprintf(report, "W9WORK %s %zu %llu %llu %llu %llu\n", id, i,
                    (unsigned long long)work.elapsed_ns, (unsigned long long)work.cpu_ns,
                    (unsigned long long)work.units, (unsigned long long)work.batches);
        }
        CHECK(!fflush(report));
        if (destination)
            CHECK(!fclose(report));
        free(load);
        return 0;
    }
    pid_t* pids = calloc(workers, sizeof(*pids));
    if (workers) {
        CHECK(pids);
        start_workers(pids, workers);
    }
    if (!strcmp(argv[1], "terminal"))
        run_latency_terminal(samples + 64, NULL, NULL);
    else
        run_latency_window(samples + 64, NULL, NULL);
    for (unsigned long i = 0; i < workers; ++i)
        CHECK(!kill(pids[i], SIGTERM));
    for (unsigned long i = 0; i < workers; ++i) {
        int status;
        CHECK(waitpid(pids[i], &status, 0) == pids[i] && WIFSIGNALED(status) &&
              WTERMSIG(status) == SIGTERM);
    }
    free(pids);
    return 0;
}
