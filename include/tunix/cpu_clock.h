// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>

// Native identity, not authority. Zero generations select a current process
// by PID only; explicit thread lookup requires its captured generation.
struct tunix_clock_target {
    int32_t pid, tid;
    uint64_t process_generation, thread_incarnation;
};

enum { TU_CLOCK_IDENTITY = 0, TU_CLOCK_LOOKUP = 1 };
