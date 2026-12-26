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
    uint32_t mask = UINT32_MAX; ///< Linux bitset filter. Ordinary subscriptions match all wakes.
};

/// Pin both ordinary words, update the second under their ordered bucket
/// locks, and wake up to first_count and conditionally second_count waiters.
/// transform returns the replacement and whether to wake the second key
/// from its original contents. Thread context. Returns the total or -errno.
struct FutexUpdate {
    uint32_t replacement;
    bool wake_second;
};

using FutexTransform = FutexUpdate (*)(uint32_t old, uint32_t operand);
long futex_wake_op(uintptr_t first, unsigned first_count, uintptr_t second, unsigned second_count,
                   bool private_key, FutexTransform transform, uint32_t operand);

void futex_subscribe(FutexWaiter&);
void futex_unsubscribe(FutexWaiter&);
/// Wake invalidated subscriptions after object keys have been marked. No VM locks held.
void futex_wake_invalidated();
}
