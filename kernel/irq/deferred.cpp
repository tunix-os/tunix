// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/deferred.hpp>

namespace kernel::irq {

// Queue ownership coalesces repeated submissions of the same work item.
// The queue itself supplies no locking; CPU-local callers exclude interrupts.
Submit DeferredQueue::enqueue(DeferredWork& work) {
    if (!work.callback)
        return Submit::invalid;
    if (work.owner_)
        return work.owner_ == this ? Submit::coalesced : Submit::invalid;
    work.owner_ = this;
    work.next_ = nullptr;
    if (tail_)
        tail_->next_ = &work;
    else
        head_ = &work;
    tail_ = &work;
    if (++count_ > high_water_)
        high_water_ = count_;
    return Submit::queued;
}

// Unlink before claiming execution so a callback can enqueue itself again.
// Execution ownership still prevents reclamation until complete() is called.
DeferredWork* DeferredQueue::take() {
    auto* work = head_;
    if (!work)
        return nullptr;
    head_ = work->next_;
    if (!head_)
        tail_ = nullptr;
    work->next_ = nullptr;
    work->owner_ = nullptr;
    work->executing_ = true; // Claim before the consumer reenables interrupts.
    --count_;
    return work;
}

// Removal cancels queue membership only. A callback already taken by the
// consumer is executing and requires a separate lifetime/cancellation check.
bool DeferredQueue::remove(DeferredWork& work) {
    if (work.owner_ != this)
        return false;
    DeferredWork* previous = nullptr;
    for (auto* node = head_; node; previous = node, node = node->next_) {
        if (node != &work)
            continue;
        if (previous)
            previous->next_ = node->next_;
        else
            head_ = node->next_;
        if (tail_ == node)
            tail_ = previous;
        node->next_ = nullptr;
        node->owner_ = nullptr;
        --count_;
        return true;
    }
    return false;
}
}
