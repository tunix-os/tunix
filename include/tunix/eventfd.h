// Copyright (c) 2026 Tunix contributors
// SPDX-License-Identifier: GPL-2.0-or-later
#pragma once

/** Linux-compatible event counters. NONBLOCK and CLOEXEC use TU_O_* values. */
enum {
    TU_EVENTFD = 284,
    TU_EVENTFD2 = 290,
    TU_EFD_SEMAPHORE = 1,
};
