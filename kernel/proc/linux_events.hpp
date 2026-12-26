// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::user::linux_events {
/// Create (fd = -1) or update a signal selector in the caller's private
/// table. The mask is a checked 64-bit user word. Returns fd or -errno.
long signal_file(int fd, uintptr_t mask, size_t bytes, unsigned flags);

/// Publish a charged event description backed by a native timer. Returns fd or -errno.
long timer_file(int clock, unsigned flags);
/// Update or inspect a pinned timer. Timespec pairs use signed seconds and nanoseconds.
/// Caller must be in thread context, with no descriptor table or queue locks held.
long set_timer(int fd, unsigned flags, uintptr_t value, uintptr_t previous);
long get_timer(int fd, uintptr_t value);
/// Reproject absolute UTC timers after replacing the wall clock. Called under
/// the serialized clock-step gate, outside the clock's publication lock.
void step_clock(uint64_t generation, uint64_t cutoff);
}
