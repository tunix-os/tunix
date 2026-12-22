// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/user_memory.hpp>
#include <kernel/poll.hpp>

namespace kernel::user {
// Stack-owned subscription. The caller pins key until after unsubscribe; the
// bucket protects membership through wake completion. No callbacks under locks.
struct FutexWaiter {
    const FutexKey* key;
    uint64_t expected;
    bool notified = false, invalid = false;
    FutexWaiter* next = nullptr;
    FutexWaiter* previous = nullptr;
    thread::Thread* owner;
    thread::WaitQueue queue;
    ipc::PollWait* poll = nullptr;
};

void futex_subscribe(FutexWaiter&);
void futex_unsubscribe(FutexWaiter&);
/// Wake invalidated subscriptions after object keys have been marked. No VM locks held.
void futex_wake_invalidated();
}
