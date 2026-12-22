// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

/* Only the separately built benchmark compositor records these edges. One
 * outstanding input drives one damage commit in the measurement client. */
#ifdef TUNIX_FRAME_TRACE
#include <stdint.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

struct frame_probe {
    unsigned sequence, input_ms;
    uint64_t dispatch, commit, paint, submit;
};
extern struct frame_probe probe;

static inline uint64_t probe_now(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

#define PROBE_STAMP(field) (probe.field = probe_now())
#else
#define PROBE_STAMP(field) ((void)0)
#endif
