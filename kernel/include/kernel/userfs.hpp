// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once

#include <stdint.h>

namespace kernel::user {
struct Process;
}

namespace kernel::userfs {
/// Native provider operations in thread context. Returns a result or negative errno.
long control(unsigned operation, int fd, uintptr_t argument, uint64_t size);

/// Disconnect all providers belonging to a retiring process image, including
/// those whose descriptors remain referenced by a fork child.
void retire_process(user::Process&);
}
