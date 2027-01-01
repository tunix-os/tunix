// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#define GLFW_INCLUDE_ES2
#include <GLFW/glfw3.h>
#include "renderer.h"
#include <stdbool.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static bool key_pressed, key_released;
static unsigned typed_a;
static bool resized;
static bool platform_error;
static int expected_width, expected_height;

static void report_error(int code, const char* description) {
    platform_error |= code == GLFW_PLATFORM_ERROR;
    fprintf(stderr, "GLFW error %#x: %s\n", code, description);
}

static void key(struct GLFWwindow* window, int code, int scan, int action, int mods) {
    (void)window;
    (void)scan;
    (void)mods;
    if (code == GLFW_KEY_A) {
        key_pressed |= action == GLFW_PRESS;
        key_released |= action == GLFW_RELEASE;
    }
}

static void character(struct GLFWwindow* window, unsigned codepoint) {
    (void)window;
    typed_a += codepoint == 'a';
}

static void framebuffer(struct GLFWwindow* window, int width, int height) {
    (void)window;
    resized |= width == expected_width && height == expected_height;
}

static void require(bool passed, const char* message) {
    if (!passed) {
        fprintf(stderr, "GLFW interoperability: %s\n", message);
        exit(1);
    }
}

static void present(struct GLFWwindow* window, int width, int height, float r, float g, float b) {
    glViewport(0, 0, width, height);
    glClearColor(r, g, b, 1);
    glClear(GL_COLOR_BUFFER_BIT);
    glfwSwapBuffers(window);
    require(glGetError() == GL_NO_ERROR, "GLES clear and swap");
}

static uint64_t clock_ns(clockid_t clock) {
    struct timespec now;
    require(!clock_gettime(clock, &now), "animation clock");
    return (uint64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

struct GameInput {
    uint64_t callback, consumed, tick;
};

struct Game {
    struct GameInput* rows;
    unsigned count, posted;
    bool quit;
};

static void game_key(GLFWwindow* window, int code, int scan, int action, int mods) {
    const uint64_t arrived = clock_ns(CLOCK_MONOTONIC);
    (void)scan;
    (void)mods;
    struct Game* game = glfwGetWindowUserPointer(window);
    if (action != GLFW_PRESS)
        return;
    if (code == GLFW_KEY_Q)
        game->quit = true;
    if (code == GLFW_KEY_A && game->posted < game->count)
        game->rows[game->posted++].callback = arrived;
}

static void game_loop(const char* rate, const char* samples, const GLFWvidmode* mode) {
    char* end;
    unsigned long hz = strtoul(rate, &end, 10);
    require(!*end && *rate && (hz == 0 || hz == 60 || hz == 120), "simulation rate");
    unsigned long count = strtoul(samples, &end, 10);
    require(!*end && count && count <= UINT32_MAX, "game sample count");
    struct Game game = {.rows = calloc(count, sizeof(*game.rows)), .count = count};
    require(game.rows != NULL, "game samples");
    glfwWindowHintString(GLFW_WAYLAND_APP_ID, "org.tunix.GameLatency");
    GLFWwindow* window = glfwCreateWindow(192, 128, "Game input latency", NULL, NULL);
    require(window != NULL, "game Wayland window");
    glfwMakeContextCurrent(window);
    require(accelerated_context(), "accelerated EGL context");
    glfwSwapInterval(0);
    glfwSetWindowUserPointer(window, &game);
    glfwSetKeyCallback(window, game_key);
    int width, height;
    glfwGetFramebufferSize(window, &width, &height);
    present(window, width, height, 64.f / 255, 32.f / 255, 128.f / 255);
    const uint64_t epoch = clock_ns(CLOCK_MONOTONIC);
    const uint64_t second = UINT64_C(1000000000);
    uint64_t tick = 1, missed = 0;
    unsigned consumed = 0;
    while (!game.quit && !glfwWindowShouldClose(window)) {
        if (hz) {
            const uint64_t now = clock_ns(CLOCK_MONOTONIC);
            const uint64_t deadline = epoch + tick * second / hz;
            if (now < deadline) {
                glfwWaitEventsTimeout((deadline - now) / 1e9);
                continue;
            }
            glfwPollEvents();
        } else if (consumed == game.posted) {
            glfwWaitEvents();
        }
        const uint64_t now = clock_ns(CLOCK_MONOTONIC);
        const uint64_t due = hz ? ((now - epoch + 1) * hz - 1) / second : tick;
        missed += due - tick;
        tick = due + 1;
        while (consumed < game.posted) {
            struct GameInput* sample = &game.rows[consumed++];
            sample->consumed = now;
            sample->tick = due;
            glfwGetFramebufferSize(window, &width, &height);
            present(window, width, height, (64 + consumed % 64) / 255.f, 32.f / 255, 128.f / 255);
        }
    }
    require(consumed == count && !platform_error, "all game inputs consumed");
    const char* destination = getenv("LATENCY_REPORT");
    FILE* report = destination ? fopen(destination, "a") : stdout;
    require(report != NULL, "open game trace");
    fprintf(report, "P0GAME %lu %d %llu %llu\n", hz, mode->refreshRate, (unsigned long long)epoch,
            (unsigned long long)missed);
    for (unsigned i = 0; i < consumed; ++i)
        fprintf(report, "P0INPUT %u %llu %llu %llu\n", i + 1,
                (unsigned long long)game.rows[i].callback,
                (unsigned long long)game.rows[i].consumed, (unsigned long long)game.rows[i].tick);
    require(!fflush(report) && (!destination || !fclose(report)), "write game trace");
    glfwDestroyWindow(window);
    free(game.rows);
}

static volatile sig_atomic_t redraw_stopped;

static void stop_redraw(int signum) {
    (void)signum;
    redraw_stopped = 1;
}

static void redraw(void) {
    require(signal(SIGTERM, stop_redraw) != SIG_ERR, "register redraw stop");
    GLFWwindow* window = glfwCreateWindow(420, 280, "Background redraw", NULL, NULL);
    require(window != NULL, "background Wayland window");
    glfwMakeContextCurrent(window);
    require(accelerated_context(), "accelerated EGL context");
    glfwSwapInterval(1);
    const uint64_t start = clock_ns(CLOCK_MONOTONIC);
    unsigned frames = 0;
    while (!redraw_stopped && !glfwWindowShouldClose(window)) {
        glfwPollEvents();
        int width, height;
        glfwGetFramebufferSize(window, &width, &height);
        present(window, width, height, .7f, .6f, (frames % 2) / 2.f);
        ++frames;
    }
    printf("P0REDRAW %u %llu\n", frames, (unsigned long long)(clock_ns(CLOCK_MONOTONIC) - start));
    require(frames > 1 && !platform_error, "background display made progress");
    glfwDestroyWindow(window);
}

static void animate(GLFWmonitor* monitor, const GLFWvidmode* mode, const char* shape,
                    const char* frames, unsigned percent) {
    const bool full = !strcmp(shape, "fullscreen");
    const bool fixed = !strcmp(shape, "fixed");
    require(full || fixed || !strcmp(shape, "window"), "animation shape");
    char* end;
    const unsigned long count = strtoul(frames, &end, 10);
    require(count && !*end && count <= SIZE_MAX / sizeof(uint64_t), "animation sample count");
    uint64_t* duration = calloc(count, sizeof(*duration));
    require(duration != NULL, "animation samples");
    // The compositor's suggested floating size depends on panel height. Send
    // min=max in the *initial* xdg_toplevel commit, before the first configure.
    // A later size request can race that configure and change the workload.
    // wl_output modes are physical. GLFW requests an xdg_toplevel in
    // logical units, then rounds its fractional-scale buffer to the
    // nearest pixel. A non-divisible mode can lose a pixel at an edge.
    const int logical_width = (int)((int64_t)mode->width * 100 / percent);
    const int logical_height = (int)((int64_t)mode->height * 100 / percent);
    const int requested_width = full    ? logical_width
                                : fixed ? logical_width * 2 / 3
                                        : logical_width * 3 / 4;
    const int requested_height = full    ? logical_height
                                 : fixed ? logical_height * 2 / 3
                                         : logical_height * 3 / 4;
    if (fixed) {
        glfwWindowHint(GLFW_RESIZABLE, GLFW_FALSE);
        shape = "window";
    }
    GLFWwindow* window = glfwCreateWindow(requested_width, requested_height, "W9 animation",
                                          full ? monitor : NULL, NULL);
    require(window != NULL, "animation Wayland window");
    glfwMakeContextCurrent(window);
    require(accelerated_context(), "accelerated EGL context");
    glfwSwapInterval(1);
    int width, height;
    if (full)
        glfwSetInputMode(window, GLFW_CURSOR, GLFW_CURSOR_HIDDEN);
    // Run through initial configure, shader preparation, and buffer reuse.
    for (unsigned i = 0; i < 12; ++i) {
        glfwPollEvents();
        glfwGetFramebufferSize(window, &width, &height);
        present(window, width, height, i / 12.f, 0.5f, 0.2f);
    }
    int w, h;
    float sx, sy;
    glfwGetWindowSize(window, &w, &h);
    glfwGetWindowContentScale(window, &sx, &sy);
    require(sx == percent / 100.f && sy == sx, "animation fractional surface scale");
    require(width == ((int64_t)w * percent + 50) / 100 &&
                height == ((int64_t)h * percent + 50) / 100,
            "animation native framebuffer pixels");
    if ((fixed || full) && (w != requested_width || h != requested_height)) {
        fprintf(stderr, "GLFW paired animation requested %dx%d, received %dx%d\n", requested_width,
                requested_height, w, h);
        exit(1);
    }
    const uint64_t cpu = clock_ns(CLOCK_PROCESS_CPUTIME_ID);
    const uint64_t start = clock_ns(CLOCK_MONOTONIC);
    uint64_t previous = start;
    for (unsigned long frame = 0; frame < count; ++frame) {
        glfwPollEvents();
        require(!glfwWindowShouldClose(window), "animation window still live");
        int current_width, current_height;
        glfwGetFramebufferSize(window, &current_width, &current_height);
        require(current_width == width && current_height == height, "stable animation geometry");
        present(window, width, height, (frame % 64) / 64.f, 0.5f, 0.2f);
        const uint64_t now = clock_ns(CLOCK_MONOTONIC);
        duration[frame] = now - previous;
        previous = now;
    }
    const uint64_t elapsed_cpu = clock_ns(CLOCK_PROCESS_CPUTIME_ID) - cpu;
    const int refresh = mode->refreshRate;
    glfwDestroyWindow(window);
    require(!platform_error, "animation event queue");
    printf("W9ANIM %s %d %d %d %llu %llu\n", shape, width, height, refresh,
           (unsigned long long)(previous - start), (unsigned long long)elapsed_cpu);
    for (unsigned long frame = 0; frame < count; ++frame)
        printf("W9SWAP %s %lu %llu\n", shape, frame + 1, (unsigned long long)duration[frame]);
    free(duration);
}

int main(int argc, char** argv) {
    const bool managed_window = argc == 2 && !strcmp(argv[1], "--desktop");
    glfwSetErrorCallback(report_error);
    glfwInitHint(GLFW_PLATFORM, GLFW_PLATFORM_WAYLAND);
    require(glfwInit() && glfwGetPlatform() == GLFW_PLATFORM_WAYLAND, "native Wayland platform");
    GLFWmonitor* monitor = glfwGetPrimaryMonitor();
    const GLFWvidmode* mode = monitor ? glfwGetVideoMode(monitor) : NULL;
    const char* name = monitor ? glfwGetMonitorName(monitor) : NULL;
    require(mode && mode->width > 0 && mode->height > 0 && mode->refreshRate >= 0 && name && *name,
            "named output with a current mode");
    glfwWindowHint(GLFW_CONTEXT_CREATION_API, GLFW_EGL_CONTEXT_API);
    glfwWindowHint(GLFW_CLIENT_API, GLFW_OPENGL_ES_API);
    glfwWindowHint(GLFW_CONTEXT_VERSION_MAJOR, 2);
    glfwWindowHint(GLFW_DECORATED, GLFW_FALSE);
    if (argc == 4 && !strcmp(argv[1], "--game")) {
        game_loop(argv[2], argv[3], mode);
        glfwTerminate();
        return 0;
    }
    if (argc == 2 && !strcmp(argv[1], "--redraw")) {
        redraw();
        glfwTerminate();
        return 0;
    }
    int x, y, width, height;
    float sx, sy;
    glfwGetMonitorPos(monitor, &x, &y);
    glfwGetMonitorContentScale(monitor, &sx, &sy);
    require(!x && !y, "logical origin");
    expected_width = mode->width;
    expected_height = mode->height;

    if ((argc == 4 || argc == 5) && !strcmp(argv[1], "--animate")) {
        char* end;
        unsigned long percent = argc == 5 ? strtoul(argv[4], &end, 10) : 100;
        require((argc == 4 || !*end) && percent >= 100 && percent <= UINT32_MAX,
                "animation output scale");
        // Legacy wl_output scale is integral. Validate the exact scale
        // separately once the window has entered the output.
        require(sx == (percent + 99) / 100 && sy == sx, "integer output scale");
        animate(monitor, mode, argv[2], argv[3], percent);
        glfwTerminate();
        return 0;
    }
    require(sx == 1 && sy == 1, "unit scale");
    GLFWwindow* window = glfwCreateWindow(128, 96, "Tunix GLFW", NULL, NULL);
    require(window != NULL, "GLES window through EGL");
    glfwMakeContextCurrent(window);
    require(accelerated_context(), "accelerated EGL context");
    glfwSwapInterval(1);
    glfwGetFramebufferSize(window, &width, &height);
    require(managed_window ? width > 0 && height > 0 : width == 128 && height == 96,
            "initial framebuffer geometry");
    present(window, width, height, 0, 0, 1);

    glfwSetFramebufferSizeCallback(window, framebuffer);
    glfwSetKeyCallback(window, key);
    glfwSetCharCallback(window, character);
    glfwSetWindowMonitor(window, monitor, 0, 0, expected_width, expected_height, GLFW_DONT_CARE);
    double deadline = glfwGetTime() + 5;
    while (!resized && glfwGetTime() < deadline)
        glfwWaitEventsTimeout(0.1);
    glfwGetFramebufferSize(window, &width, &height);
    require(resized && width == expected_width && height == expected_height,
            "fullscreen configure updates the framebuffer");
    present(window, width, height, 19.f / 255, 149.f / 255, 223.f / 255);
    if (managed_window)
        glfwSetInputMode(window, GLFW_CURSOR, GLFW_CURSOR_HIDDEN);
    puts("GLFW Wayland fullscreen ready");
    fflush(stdout);
    double redraw = glfwGetTime() + 0.1;
    deadline = redraw + 10;
    while (!(key_pressed && key_released && typed_a >= 2) && glfwGetTime() < deadline) {
        glfwWaitEventsTimeout(0.1);
        if (glfwGetTime() >= redraw) {
            /* Keep presenting while the host observes this independent client. */
            present(window, width, height, 19.f / 255, 149.f / 255, 223.f / 255);
            redraw = glfwGetTime() + 0.1;
        }
    }
    require(key_pressed && key_released && typed_a >= 2, "physical key, text and repeat callbacks");
    require(!platform_error, "Wayland event and Compose initialization");

    glfwDestroyWindow(window);
    glfwTerminate();
    puts("GLFW Wayland output, EGL resize and keyboard passed");
    return 0;
}
