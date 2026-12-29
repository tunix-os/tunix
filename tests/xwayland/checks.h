// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <tunix/process_info.h>
#include <tunix/seat.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <X11/Xlib.h>
#include <X11/Xauth.h>
#include <xcb/xcb.h>

#define CHECK(expr)                                                                                \
    do {                                                                                           \
        if (!(expr)) {                                                                             \
            fprintf(stderr, "Xwayland %s:%d: %s (errno %d)\n", __FILE__, __LINE__, #expr, errno);  \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static inline uint64_t monotonic_ns(void) {
    struct timespec ts;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &ts));
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

void pause_tick(void);
void inject(unsigned kind, int a, int b);
void stop_child(pid_t* child);
void expect_pixels(unsigned color);
int serve_panel(int fd);
void test_outputs(int fd);
void test_programs(void);
void test_windows(void);
void test_exchange(void);
void expect_focus(Display* d, Window w);
void expect_box(Display* d, Window w, int x, int y, int width, int height);
void test_shm(xcb_connection_t* conn);
