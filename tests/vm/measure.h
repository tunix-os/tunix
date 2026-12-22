// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <tunix/sysctl.h>
#include <sys/mman.h>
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

enum { page = 4096, span = 512 * page };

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
