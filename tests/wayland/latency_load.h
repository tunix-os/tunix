// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <signal.h>
#include <sys/types.h>
#include <time.h>

enum LoadKind { LOAD_CPU, LOAD_IO, LOAD_GPU, LOAD_RENDER };

struct LatencyWorker {
    pid_t pid;
    int report;
};

struct LatencyWork {
    uint64_t elapsed_ns, cpu_ns, units, batches;
};

// With no worker, time swaps for duration_ns, then exercise resizing.
// A background worker runs until signalled for an entire input measurement.
int swap_workload(int ready_fd, volatile sig_atomic_t* stop, struct LatencyWork* work,
                  bool translucent, uint64_t duration_ns);
uint64_t latency_clock(clockid_t clock);
int latency_worker_start(struct LatencyWorker* worker, enum LoadKind kind);
int latency_worker_stop(struct LatencyWorker* worker, struct LatencyWork* work);
