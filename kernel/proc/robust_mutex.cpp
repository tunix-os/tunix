// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "user_internal.hpp"
#include <tunix/robust_mutex.h>

namespace kernel::user {
namespace {
uint64_t next_owner = 1;

struct Key {
    FutexKey value;

    ~Key() {
        release_futex_key(value);
    }
};

bool read_node(Space& space, uintptr_t entry, Key& key, uint64_t& value) {
    return acquire_futex_key(space, entry & ~TU_ROBUST_SHARED, !(entry & TU_ROBUST_SHARED),
                             key.value, value, true);
}

bool owns(const Task& task, uint64_t value) {
    return (value & TU_ROBUST_TAG) && (value & TU_ROBUST_OWNER) == task.robust_owner;
}

void clear_pending(Task& task) {
    constexpr uintptr_t empty = 0;
    task.robust_skip_pending =
        !copy_to(*task.process->space, task.robust_head + offsetof(tunix_robust_head, pending),
                 &empty, sizeof(empty));
}

// Linux UAPI robust_list_head: the singly linked list is circular, and the
// futex word may precede the link. glibc tags PI links in bit 0. We do not
// implement the Linux PI ownership protocol or modify those futexes.
struct LinuxHead {
    uintptr_t first;
    intptr_t offset;
    uintptr_t pending;
};

static_assert(sizeof(LinuxHead) == 24);

void linux_abandon(Task& task, Space& space, uintptr_t entry, intptr_t offset, bool pending) {
    if (!entry || entry & 1)
        return;
    const uintptr_t address = entry + uintptr_t(offset);
    if ((offset < 0 ? address > entry : address < entry) || (address & 3))
        return;
    Key key;
    uint64_t value;
    if (!acquire_futex_key(space, address, false, key.value, value))
        return;
    constexpr uint32_t tid_mask = 0x3fffffff, owner_died = 0x40000000, waiters = 0x80000000;
    if (pending && !value) {
        // The unlock CAS may have finished just before its wake.
        futex_wake_key(key.value, 1);
        return;
    }
    if ((value & tid_mask) != uint32_t(task.tid))
        return;
    for (;;) {
        auto expected = value;
        if (exchange_futex_word(space, key.value, expected, owner_died | (value & waiters))) {
            if (value & waiters)
                futex_wake_key(key.value, 1);
            return;
        }
        if (expected == value || expected != (value | waiters))
            return;
        value = expected;
    }
}

void linux_retire(Task& task, Space& space) {
    LinuxHead head;
    const auto sentinel = task.robust_head;
    task.robust_head = 0;
    if (!copy_from(space, &head, sentinel, sizeof(head)))
        return;
    // Match Linux ROBUST_LIST_LIMIT, including for cyclic/malformed lists.
    auto entry = head.first;
    for (unsigned budget = 2048; budget && entry && entry != sentinel; --budget) {
        uintptr_t next;
        if (!copy_from(space, &next, entry & ~uintptr_t(1), sizeof(next)))
            break;
        if (entry != head.pending)
            linux_abandon(task, space, entry, head.offset, false);
        entry = next;
        if (!(budget & 63))
            thread::yield();
    }
    linux_abandon(task, space, head.pending, head.offset, true);
}

bool abandon(Task& task, Space& space, Key& key, uint64_t value) {
    if (!owns(task, value))
        return false;
    for (;;) {
        const uint64_t dead = TU_ROBUST_TAG | TU_ROBUST_DIED | (value & TU_ROBUST_WAITERS);
        auto expected = value;
        if (exchange_futex_word(space, key.value, expected, dead)) {
            if (value & TU_ROBUST_WAITERS)
                futex_wake_key(key.value, 1);
            return true;
        }
        // A contender can publish a wake obligation. Nobody else can make a
        // valid owner transition until we release this retired owner's word.
        if (expected == value || expected != (value | TU_ROBUST_WAITERS))
            return false;
        value = expected;
    }
}
}

long robust_register(Task& task, uintptr_t head) {
    if ((head & 7) || !valid_range(head, sizeof(tunix_robust_head)))
        return -TU_EINVAL;
    if (task.robust_head)
        return task.robust_head == head ? long(task.robust_owner) : -TU_EBUSY;
    auto owner = __atomic_load_n(&next_owner, __ATOMIC_RELAXED);
    do {
        if (owner > TU_ROBUST_OWNER)
            return -TU_EOVERFLOW;
    } while (!__atomic_compare_exchange_n(&next_owner, &owner, owner + 1, false, __ATOMIC_RELAXED,
                                          __ATOMIC_RELAXED));
    task.robust_head = head;
    task.robust_owner = owner;
    return long(owner);
}

long robust_unlock(Task& task, uintptr_t entry) {
    if (!task.robust_head)
        return -TU_EINVAL;
    auto& space = *task.process->space;
    uintptr_t pending;
    if (!copy_from(space, &pending, task.robust_head + offsetof(tunix_robust_head, pending),
                   sizeof(pending)) ||
        pending != entry)
        return -TU_EFAULT;
    Key key;
    uint64_t value;
    if (!read_node(space, entry, key, value) || !owns(task, value))
        return -TU_EPERM;
    for (;;) {
        const bool sleeping = (value & TU_ROBUST_WAITERS) && futex_has_waiters(key.value);
        const uint64_t released = TU_ROBUST_TAG |
                                  ((value & TU_ROBUST_DIED) ? TU_ROBUST_BROKEN : 0) |
                                  (sleeping ? TU_ROBUST_WAITERS : 0);
        auto expected = value;
        if (exchange_futex_word(space, key.value, expected, released)) {
            // The syscall owns retirement until return. The old mutex address
            // may be unmapped now; touch only the TCB and the pinned wait key.
            clear_pending(task);
            if (value & TU_ROBUST_WAITERS)
                futex_wake_key(key.value, sleeping && !(value & TU_ROBUST_DIED) ? 1 : UINT32_MAX);
            return 0;
        }
        if (expected == value || expected != (value | TU_ROBUST_WAITERS))
            return -TU_EFAULT;
        value = expected;
    }
}

void robust_return(Task& task, const x86::InterruptFrame& frame) {
    if (task.process->space->abi == ExecutionAbi::native &&
        robust_unlock_committed(*task.process->space, frame.rip, frame.rflags))
        clear_pending(task);
}

void robust_retire(Task& task, Space& space) {
    if (!task.robust_head)
        return;
    if (space.abi == ExecutionAbi::linux_x86_64)
        return linux_retire(task, space);
    tunix_robust_head head;
    if (copy_from(space, &head, task.robust_head, sizeof(head))) {
        // Retirement work is bounded by the process's mapping footprint.
        // Every successful step changes the owner, so a stable cycle stops
        // on its first repeat. A racing malformed list also has a work bound.
        size_t budget = mapped_bytes(space) / sizeof(tunix_robust_node);
        for (auto entry = head.first; entry && budget; --budget) {
            {
                Key key;
                uint64_t value;
                uintptr_t next;
                if (!read_node(space, entry, key, value) || !owns(task, value) ||
                    !copy_from(space, &next,
                               (entry & ~TU_ROBUST_SHARED) + offsetof(tunix_robust_node, next),
                               sizeof(next)) ||
                    !abandon(task, space, key, value))
                    break;
                entry = next;
            }
            if (!(budget & 63))
                thread::yield();
        }
        // Acquisition can have won the CAS before insertion, or unlock may
        // have unlinked the node while still owning it.
        if (head.pending && !task.robust_skip_pending) {
            Key key;
            uint64_t value;
            if (read_node(space, head.pending, key, value) && !abandon(task, space, key, value) &&
                (value & (TU_ROBUST_TAG | TU_ROBUST_WAITERS | TU_ROBUST_OWNER)) ==
                    (TU_ROBUST_TAG | TU_ROBUST_WAITERS))
                futex_wake_key(key.value, 1);
        }
    }
    task.robust_owner = 0;
    task.robust_head = 0;
    task.robust_skip_pending = false;
}
}
