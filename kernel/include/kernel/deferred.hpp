// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stddef.h>

namespace kernel::irq {
class DeferredQueue;

/**
 * Intrusive work must stay at a stable address throughout queue membership
 * and callback execution. A callback may be running and requeued simultaneously.
 *
 * Stable-address work item owned by its producer, not by the queue.
 * Cancellation of queue membership does not stop an already executing callback;
 * retain the item and callback context until both forms of ownership end.
 * @see [Subsystem contract](design.md)
 */
struct DeferredWork {
    using Callback = void (*)(void*);

    constexpr explicit DeferredWork(Callback function, void* argument = nullptr)
        : callback(function), context(argument) {}

    DeferredWork(const DeferredWork&) = delete;
    DeferredWork& operator=(const DeferredWork&) = delete;
    const Callback callback; ///< Fixed callback for the entire work-item lifetime.
    void* const context;     ///< Borrowed argument retained by the producer through execution.

    bool executing() const {
        return executing_;
    } // Owner CPU, with IRQ exclusion.
private:
    friend class DeferredQueue;
    DeferredWork* next_ = nullptr;
    DeferredQueue* owner_ = nullptr;
    bool executing_ = false;
};
enum class Submit { queued, coalesced, invalid };

/**
 * Intrusive FIFO; callers serialize access. No fixed capacity or allocation:
 * each live node contributes its own queue storage. Never use from NMI.
 *
 * Externally serialized intrusive queue with coalescing admission.
 * Enqueue a stable DeferredWork, take it for execution, then complete it after
 * its last callback access. A callback may have requeued the same item.
 * @see [Subsystem contract](design.md)
 */
class DeferredQueue {
public:
    DeferredQueue() = default;
    DeferredQueue(const DeferredQueue&) = delete;
    DeferredQueue& operator=(const DeferredQueue&) = delete;
    Submit enqueue(DeferredWork& work);
    DeferredWork* take();

    // Complete execution ownership only; a callback's self-requeued node
    // remains independently owned by its queue.
    void complete(DeferredWork& work) {
        work.executing_ = false;
    }

    bool remove(DeferredWork& work); // Cold cancellation path, O(n).

    size_t pending() const {
        return count_;
    }

    size_t high_water() const {
        return high_water_;
    }

private:
    DeferredWork* head_ = nullptr;
    DeferredWork* tail_ = nullptr;
    size_t count_ = 0, high_water_ = 0;
};

// Current CPU only; a node stays CPU-affine until quiescent. Remote submission
// needs a future mailbox, not direct access to another CPU's queue.
// Work must remain alive until all queued/running callbacks
// finish. Requeue from a callback is permitted; recursive drains are rejected.
// After startup, a pinned worker runs callbacks with IF set. Callbacks may be
// preempted but cannot block or allocate. Submission never allocates.
Submit defer(DeferredWork& work);
size_t drain_deferred(size_t budget);
}
