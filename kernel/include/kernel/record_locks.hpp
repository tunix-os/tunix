// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/abi.h>

namespace kernel::vfs {
struct File;
struct Files;

/** Traditional advisory ranges are process-owned. The incarnation is never
 * recycled, while the PID is returned only as conflict information. */
struct RecordOwner {
    uint64_t identity = 0;
    int32_t pid = 0;
};

long record_lock(Files&, int, File&, RecordOwner, int command, tunix_flock&);
/// Called under Files::lock before removing or replacing a descriptor.
/// A true result requires record_notify() after unlocking.
bool record_close(Files&, File*);
/// Drain deferred range reclamation and wake pending inode waiters.
/// Called after descriptor-table and enrollment locks have been dropped.
void record_notify();
void record_exit(Files&, RecordOwner);
/// Move surviving locks to the committed exec table, retiring CLOEXEC locks.
void record_exec(Files& old, Files& replacement, RecordOwner, bool closed_exec);
}
