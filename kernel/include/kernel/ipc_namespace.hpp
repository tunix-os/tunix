// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/ipc_name.hpp>

namespace kernel::ipc {
/// IDs and keys are scoped together. Admission still draws from global and
/// owner budgets, so opening a new namespace cannot multiply those limits.
struct SystemVNames {
    SpinLock lock;
    ObjectIndex ids, keys;
    int next_id = 1;
};

struct Namespace {
    thread::Mutex shared_lock, queue_lock;
    IpcNames shared, queues;
    SystemVNames segments, messages, semaphores;
};

/// Valid through the calling process's last thread. Never use in an
/// attachment retirement callback, which may run in another process.
Namespace& current_namespace();
void retire_named_memory(Namespace&);
void retire_posix_queues(Namespace&);
void retire_sysv_memory(Namespace&);
void retire_messages(Namespace&);
void retire_semaphores(Namespace&);
}
