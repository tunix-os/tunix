#include "xdg-shell-client.h"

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
static void run_latency_window(unsigned last) {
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
        if (sequence > last)
            break;
    }
    destroy_window(&window);
}

static void run_latency_terminal(unsigned last) {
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
    }
    fputs("\033[?1049l\033[?25h", stdout);
    fflush(stdout);
    CHECK(!tcsetattr(STDIN_FILENO, TCSANOW, &saved));
    CHECK(complete);
}

static void start_workers(pid_t *pids, size_t count) {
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

int main(int argc, char **argv) {
    if (argc == 1) {
        run_latency_window(1064);
        return 0;
    }
    CHECK(argc == 4 && (!strcmp(argv[1], "gui") || !strcmp(argv[1], "terminal")));
    char *end;
    unsigned long samples = strtoul(argv[2], &end, 10);
    CHECK(*argv[2] && !*end && samples && samples <= UINT32_MAX - 65);
    unsigned long workers = strtoul(argv[3], &end, 10);
    CHECK(*argv[3] && !*end && workers <= SIZE_MAX / sizeof(pid_t));
    pid_t *pids = calloc(workers, sizeof(*pids));
    if (workers) {
        CHECK(pids);
        start_workers(pids, workers);
    }
    if (!strcmp(argv[1], "terminal"))
        run_latency_terminal(samples + 64);
    else
        run_latency_window(samples + 64);
    for (unsigned long i = 0; i < workers; ++i)
        CHECK(!kill(pids[i], SIGTERM));
    for (unsigned long i = 0; i < workers; ++i) {
        int status;
        CHECK(waitpid(pids[i], &status, 0) == pids[i] &&
              WIFSIGNALED(status) && WTERMSIG(status) == SIGTERM);
    }
    free(pids);
    return 0;
}
