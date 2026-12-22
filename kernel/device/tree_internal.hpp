// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/device_tree.hpp>
#include <kernel/spinlock.hpp>
#include <kernel/poll.hpp>
#include <tunix/internal/device_control.h>

namespace kernel::devtree {
/// Sole lock for the copied inventory, journal and current policy pointer.
/// Never acquire a backend lock, follow user pointers, allocate or notify
/// pollers while holding it. Backend publication may already hold its own lock.
extern SpinLock lock;
extern Catalog catalog;
extern uint64_t reload_pending;
extern unsigned changes; ///< Multi-record publication in progress.
extern ipc::PollSource events;
extern thread::WaitQueue changed;
void wake();
void grow_journal();

long scan(uint64_t id);
long manage(user::Process&, tunix_device_control&);
}
