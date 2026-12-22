// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/deferred.hpp>
#include <kernel/object_index.hpp>
#include <stdint.h>

namespace kernel::timer {

class Queue;

// Timer state has three distinct memberships: deadline tree, deferred queue,
// and callback execution. Reclamation must quiesce all three on the owner CPU.
struct Timer {
    using Callback = void (*)(void*);
    enum class Delivery : uint8_t { deferred, wait_timeout };

    constexpr explicit Timer(Callback fn, void* arg = nullptr, Delivery mode = Delivery::deferred)
        : delivery(mode), callback(fn), context(arg), work(deliver, this) {}

    Timer(const Timer&) = delete;
    Timer& operator=(const Timer&) = delete;
    uint64_t deadline = 0;
    uint64_t period = 0;
#if TUNIX_SCHED_WAKE_PROFILE
    uint64_t profile_irq = 0;
#endif

    // Tree absence does not imply deferred/callback quiescence.
    Queue* queue = nullptr;
    ObjectNode node;
    bool queued = false, running = false;
    bool cancelled = false;
    uint32_t owner = UINT32_MAX;
    // The wait timeout path is a bounded, IRQ-safe wake of one waiter.
    const Delivery delivery;
    Callback callback;
    void* context;
    irq::DeferredWork work;
    static void deliver(void* pointer);
};

// CPU-affine timers. Cancellation removes both tree and deferred membership;
// a running callback cannot be synchronously cancelled by itself.
bool arm(Timer& timer, uint64_t absolute_ns, uint64_t period_ns = 0);
// False means the consumer has claimed/is executing the callback: cancellation
// is requested but the object is not quiescent. Retry from process context.
bool cancel(Timer& timer);
void initialize_local();
void refresh(); // Owner CPU, IF clear; recompute timer/quantum/maintenance minimum.
bool self_test();

// Intrusive AVL queue: no allocation or population ceiling under IRQ masking.
// Equal deadlines use stable object addresses as an internal ordering tie-break.
class Queue {
public:
    bool insert(Timer& timer);
    bool remove(Timer& timer);

    Timer* first() const {
        return minimum_;
    }

    size_t size() const {
        return tree_.count();
    }

private:
    ObjectIndex tree_;
    Timer* minimum_ = nullptr;
};
}
