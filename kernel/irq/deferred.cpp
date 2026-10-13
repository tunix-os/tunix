#include <kernel/deferred.hpp>
namespace kernel::irq {
Submit DeferredQueue::enqueue(DeferredWork& work) {
    if (!work.callback) return Submit::invalid;
    if (work.owner_) return work.owner_ == this ? Submit::coalesced : Submit::invalid;
    work.owner_ = this;
    work.next_ = nullptr;
    if (tail_) tail_->next_ = &work;
    else head_ = &work;
    tail_ = &work;
    if (++count_ > high_water_) high_water_ = count_;
    return Submit::queued;
}
DeferredWork* DeferredQueue::take() {
    auto* work = head_;
    if (!work) return nullptr;
    head_ = work->next_;
    if (!head_) tail_ = nullptr;
    work->next_ = nullptr;
    work->owner_ = nullptr;
    work->executing_ = true; // Claim before the consumer reenables interrupts.
    --count_;
    return work;
}
bool DeferredQueue::remove(DeferredWork& work) {
    if (work.owner_ != this) return false;
    DeferredWork* previous = nullptr;
    for (auto* node = head_; node; previous = node, node = node->next_) {
        if (node != &work) continue;
        if (previous) previous->next_ = node->next_; else head_ = node->next_;
        if (tail_ == node) tail_ = previous;
        node->next_ = nullptr; node->owner_ = nullptr; --count_; return true;
    }
    return false;
}
}
