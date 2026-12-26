// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stddef.h>

struct tunix_stat;
struct tunix_dirent;
struct tunix_fs_info;

namespace kernel::vfs {
struct Transfer;
}

namespace kernel::x86 {
struct InterruptFrame;
}

namespace kernel::user {
struct Task;
struct Space;

/// Thread context with interrupts enabled. Applies the process confinement gate.
long dispatch_native(x86::InterruptFrame& frame);
/// Closed Linux x86-64 subset. Only explicitly compatible calls reach dispatch_native.
long dispatch_linux(Task& task, x86::InterruptFrame& frame);
/// Convert a descriptor-rights checked native snapshot to Linux x86-64 layout.
long copy_linux_stat(Space& space, uintptr_t address, const tunix_stat& value, bool extended);
long linux_ioctl(Task&, int fd, unsigned command, uintptr_t argument);
long copy_linux_statfs(Space&, uintptr_t, const tunix_fs_info&);
long copy_linux_dirent(vfs::Transfer&, size_t offset, size_t remaining, const tunix_dirent&);
}
