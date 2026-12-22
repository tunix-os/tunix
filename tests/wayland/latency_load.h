// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdint.h>
#include <sys/types.h>
#include <time.h>

enum LoadKind { LOAD_CPU, LOAD_IO, LOAD_GPU };

struct LatencyWorker {
    pid_t pid;
    int report;
};

struct LatencyWork {
    uint64_t elapsed_ns, cpu_ns, units, batches;
};

uint64_t latency_clock(clockid_t clock);
int latency_worker_start(struct LatencyWorker* worker, enum LoadKind kind);
int latency_worker_stop(struct LatencyWorker* worker, struct LatencyWork* work);
