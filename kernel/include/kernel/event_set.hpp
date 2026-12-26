// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::vfs {
struct Files;
}

namespace kernel::ipc {
struct EventDomain;

long event_set_create(unsigned flags);
long event_set_control(int set, unsigned operation, int source, uintptr_t event);
long event_set_wait(int set, uintptr_t output, int capacity, int timeout, uintptr_t mask);

/// Absolute monotonic deadline, zero for a probe and UINT64_MAX for no timeout.
long event_set_wait_until(int fd, uintptr_t output, int count, uint64_t deadline, uintptr_t mask);

/// Called under the descriptor enrollment gate before withdrawing a slot.
void event_set_retire(vfs::Files&, int fd);
/// Called with exclusive ownership of the last table reference.
void event_table_release(vfs::Files&);
}
