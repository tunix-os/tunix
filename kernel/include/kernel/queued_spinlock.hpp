// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/preempt.hpp>
#if TUNIX_SCHED_DEBUG
#include <kernel/cpu.hpp>
#include <kernel/debug.hpp>
#endif

namespace kernel {
// FIFO handoff with local spinning. Each concurrent acquisition supplies a
// distinct, stable node until unlock completes. IRQ-shared users mask IRQs;
// nodes may be CPU-owned only when no nesting can reuse the same node.
class QueuedSpinLock {
public:
    struct alignas(64) Node {
        Node* next = nullptr;
        bool waiting = false;
#if TUNIX_SCHED_DEBUG
        bool in_use = false;
#endif
    };

    constexpr QueuedSpinLock() = default;
    QueuedSpinLock(const QueuedSpinLock&) = delete;
    QueuedSpinLock& operator=(const QueuedSpinLock&) = delete;

    void lock(Node& node, bool* contended = nullptr) {
        preempt::disable();
#if TUNIX_SCHED_DEBUG
        if (node.in_use)
            debug::panic("lock", "queued spinlock node reused while owned");
        node.in_use = true;
#endif
        __atomic_store_n(&node.next, nullptr, __ATOMIC_RELAXED);
        __atomic_store_n(&node.waiting, true, __ATOMIC_RELAXED);
        auto* previous = __atomic_exchange_n(&tail_, &node, __ATOMIC_ACQ_REL);
        if (previous) {
            if (contended)
                *contended = true;
            __atomic_store_n(&previous->next, &node, __ATOMIC_RELEASE);
            while (__atomic_load_n(&node.waiting, __ATOMIC_ACQUIRE))
                asm volatile("pause");
        }
#if TUNIX_SCHED_DEBUG
        owner_ = x86::current_cpu().id.value;
#endif
    }

    void unlock(Node& node) {
#if TUNIX_SCHED_DEBUG
        if (!node.in_use || owner_ != x86::current_cpu().id.value)
            debug::panic("lock", "queued spinlock unlock on wrong CPU");
        owner_ = UINT32_MAX;
#endif
        auto* next = __atomic_load_n(&node.next, __ATOMIC_ACQUIRE);
        if (!next) {
            auto* expected = &node;
            if (!__atomic_compare_exchange_n(&tail_, &expected, nullptr, false, __ATOMIC_RELEASE,
                                             __ATOMIC_RELAXED)) {
                // A successor published its tail before linking itself. Its
                // node stays alive, and this node cannot be reused yet.
                do {
                    asm volatile("pause");
                    next = __atomic_load_n(&node.next, __ATOMIC_ACQUIRE);
                } while (!next);
            }
        }
        if (next)
            __atomic_store_n(&next->waiting, false, __ATOMIC_RELEASE);
#if TUNIX_SCHED_DEBUG
        node.in_use = false;
#endif
        preempt::enable();
    }

private:
    Node* tail_ = nullptr;
#if TUNIX_SCHED_DEBUG
    uint32_t owner_ = UINT32_MAX;
#endif
};
}
