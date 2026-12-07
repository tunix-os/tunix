#include "xdg-shell-client.h"

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include <time.h>
#include <wayland-client.h>
#include <xkbcommon/xkbcommon.h>

#define CHECK(expression) do { \
    if (!(expression)) { \
        fprintf(stderr, "Wayland scene check %d failed: %s (errno=%d)\n", __LINE__, #expression, errno); \
        exit(1); \
    } \
} while (0)

#define LATENCY_PROBE 1
#include "seat_events.h"
#include "window.h"

/* Immutable pre-painted buffers keep allocation and disk activity outside
 * the measured input path. The host matches each update by its RGB value. */
static void run_latency_window(void) {
    struct Window window = {.display = wl_display_connect(NULL)};
    CHECK(window.display);
    create_window(&window, 96, 64);
    window.width = 96;
    window.height = 64;
    enum { colors = 64 };
    struct wl_buffer *buffers[colors];
    const int bytes = window.width * window.height * 4;
    for (unsigned i = 0; i < colors; ++i) {
        int fd = backing(&window, 0x402080u + (i << 16));
        struct wl_shm_pool *pool = wl_shm_create_pool(window.shm, fd, bytes);
        buffers[i] = wl_shm_pool_create_buffer(pool, 0, window.width, window.height,
                                               window.width * 4, WL_SHM_FORMAT_XRGB8888);
        wl_shm_pool_destroy(pool);
        close(fd);
    }

    const bool profile = getenv("TUNIX_LATENCY_TRACE") != NULL;
    struct timespec delivered = {0};
    unsigned sequence = 0;
    for (;;) {
        wl_surface_attach(window.surface, buffers[sequence % colors], 0, 0);
        wl_surface_damage(window.surface, 0, 0, window.width, window.height);
        wl_surface_commit(window.surface);
        if (profile && sequence) {
            struct timespec submitted;
            clock_gettime(CLOCK_MONOTONIC, &submitted);
            char line[192];
            const int length = snprintf(line, sizeof(line), "CLIENT %u %llu %llu\n", sequence,
                   (unsigned long long)delivered.tv_sec * 1000000000 + delivered.tv_nsec,
                   (unsigned long long)submitted.tv_sec * 1000000000 + submitted.tv_nsec);
            if (length > 0 && (size_t)length < sizeof(line))
                (void)write(STDOUT_FILENO, line, (size_t)length);
        }
        if (!sequence) {
            CHECK(wl_display_roundtrip(window.display) >= 0);
            puts("Wayland latency ready");
            fflush(stdout);
        }
        while (window.input.key_presses == sequence)
            CHECK(wl_display_dispatch(window.display) >= 0);
        if (profile)
            clock_gettime(CLOCK_MONOTONIC, &delivered);
        sequence = window.input.key_presses;
        if (sequence > 1064)
            break;
    }
    destroy_window(&window);
}

int main(void) {
    run_latency_window();
    return 0;
}
