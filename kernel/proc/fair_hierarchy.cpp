// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/fair_hierarchy.hpp>
#include <new>

namespace kernel::sched {
namespace {

void require(bool valid) {
    if (!valid)
        __builtin_trap();
}

}

FairPolicy* FairHierarchy::lane(const WorkloadPath& path, uint64_t now) {
    auto* owner = &root_;
    for (unsigned i = 0; i < WorkloadPath::levels; ++i) {
        const auto id = path.ids[i];
        if (!id)
            break;
        auto* node = lanes_.find(id);
        auto* record = node ? static_cast<FairLane*>(node->object) : nullptr;
        if (!record) {
            record = pool_.acquire();
            // Every attached thread funds a full path, including during a move.
            require(record != nullptr);
            record = new (record) FairLane(renewal_);
            record->parent = owner;
            record->queue.hierarchy_ = this;
            record->proxy.lane_ = record;
            record->proxy.node_.group = true;
            const auto request = renewal_ ? renewal_(false, TU_LATENCY_AUTO) : 5000000;
            const auto weight = path.weights[i] ? path.weights[i] : 1024;
            require(record->proxy.initialize(id, weight, request));
            require(lanes_.insert(record->index, id, record));
        }
        require(record->parent == owner);
        owner = &record->queue;
    }
    require(owner->advance(now));
    return owner;
}

bool FairHierarchy::matches(const FairTask& task, const WorkloadPath& path) const {
    if (!owns(task))
        return false;
    uint64_t leaf = 0;
    for (const auto id : path.ids) {
        if (!id)
            break;
        leaf = id;
    }
    // A workload's ancestry cannot change during its lifetime.
    auto* record = task.owner_->lane_;
    return leaf == (record ? record->proxy.identity() : 0);
}

bool FairHierarchy::advance(uint64_t now) {
    if (now < now_)
        return false;
    for (auto* queue = &root_; queue; queue = child(queue->current()))
        require(queue->advance(now));
    now_ = now;
    return true;
}

void FairHierarchy::reconcile(FairPolicy* queue, uint64_t now) {
    while (auto* record = queue->lane_) {
        auto& proxy = record->proxy;
        auto* parent = record->parent;
        if (proxy.state() == FairState::running) {
            if (queue->current())
                break;
            const auto disposition = !queue->owned()  ? FairStop::retired
                                     : queue->ready() ? FairStop::ready
                                                      : FairStop::blocked;
            require(parent->stop(now, disposition));
        } else if (queue->ready()) {
            if (proxy.state() == FairState::ready)
                break;
            require(proxy.owner() ? parent->wake(proxy, now) : parent->admit(proxy, now));
        } else if (proxy.owner()) {
            if (!queue->owned())
                require(parent->retire(proxy, now));
            else if (proxy.state() == FairState::ready)
                require(parent->block_ready(proxy, now));
        }
        if (!queue->owned()) {
            require(lanes_.remove(record->index));
            pool_.release(record);
        }
        queue = parent;
    }
}

bool FairHierarchy::admit(FairTask& task, uint64_t now, int64_t lag, const WorkloadPath& path) {
    if (task.owner() || !advance(now))
        return false;
    auto* queue = lane(path, now);
    const bool admitted = queue->admit(task, now, lag);
    ready_ += admitted;
    reconcile(queue, now);
    return admitted;
}

bool FairHierarchy::relocate(FairTask& task, uint64_t now, const WorkloadPath& path) {
    if (matches(task, path))
        return true;
    int64_t lag;
    return task.state() == FairState::ready && extract(task, now, lag) &&
           admit(task, now, lag, path);
}

bool FairHierarchy::wake(FairTask& task, uint64_t now) {
    if (!owns(task) || !advance(now) || !task.owner_->wake(task, now))
        return false;
    ++ready_;
    reconcile(task.owner_, now);
    return true;
}

bool FairHierarchy::begin(uint64_t now, FairTask*& selected, uint64_t protection_ns) {
    if (current_ || !advance(now))
        return false;
    auto* queue = &root_;
    do {
        require(queue->begin(now, selected, protection_ns));
        require(selected || queue == &root_);
        queue = child(selected);
    } while (queue);
    current_ = selected;
    if (selected) {
        require(ready_ != 0);
        --ready_;
        if (selected == preferred_ && now < preferred_until_) {
            next_preference_ = now > UINT64_MAX - FairPolicy::expedited_interval_ns
                                   ? UINT64_MAX
                                   : now + FairPolicy::expedited_interval_ns;
        }
        clear_preference(*selected);
    }
    return true;
}

bool FairHierarchy::stop(uint64_t now, FairStop disposition) {
    if (!current_ || !advance(now))
        return false;
    auto* queue = current_->owner_;
    if (!queue->stop(now, disposition))
        return false;
    current_ = nullptr;
    ready_ += disposition == FairStop::ready;
    reconcile(queue, now);
    return true;
}

bool FairHierarchy::detach_current(FairTask& task, uint64_t now, int64_t& lag) {
    if (current_ != &task || !advance(now))
        return false;
    auto* queue = task.owner_;
    if (!queue->detach_current(task, now, lag))
        return false;
    current_ = nullptr;
    reconcile(queue, now);
    return true;
}

bool FairHierarchy::extract(FairTask& task, uint64_t now, int64_t& lag) {
    if (!owns(task) || !advance(now))
        return false;
    auto* queue = task.owner_;
    const bool ready = task.state() == FairState::ready;
    if (!queue->extract(task, now, lag))
        return false;
    ready_ -= ready;
    clear_preference(task);
    reconcile(queue, now);
    return true;
}

bool FairHierarchy::reweight(FairTask& task, uint64_t now, uint32_t weight) {
    return owns(task) && advance(now) && task.owner_->reweight(task, now, weight);
}

bool FairHierarchy::set_latency(FairTask& task, uint64_t now, tunix_latency_hint hint) {
    return owns(task) && advance(now) && task.owner_->set_latency(task, now, hint);
}

bool FairHierarchy::observe(uint64_t now, FairDecision& decision) {
    if (now < now_)
        return false;
    now_ = now;
    decision = {current_, false, UINT64_MAX};
    for (auto* queue = &root_; queue; queue = child(queue->current())) {
        FairDecision level;
        require(queue->observe(now, level));
        if (level.after_ns < decision.after_ns)
            decision.after_ns = level.after_ns;
        decision.preempt |= level.preempt;
    }
    // The adapter uses the timer/preempt result. Only begin() commits the
    // winning path, since a higher level can switch whole subtrees.
    return true;
}

bool FairHierarchy::expedite(FairTask& task, WakeTicket ticket) {
    // At most one CPU-wide ticket. It can change leaf order but cannot jump
    // ahead of an eligible sibling workload or make a parent eligible.
    if (!owns(task) || now_ < next_preference_ || (preferred_ && now_ < preferred_until_) ||
        !task.owner_->expedite(task, ticket))
        return false;
    preferred_ = &task;
    preferred_until_ = ticket.expires;
    return true;
}

void FairHierarchy::clear_preference(FairTask& task) {
    if (preferred_ == &task)
        preferred_ = nullptr;
#if TUNIX_KEY_LATENCY_PROFILE
    if (traced_ == &task)
        traced_ = nullptr;
#endif
}

#if TUNIX_KEY_LATENCY_PROFILE
void FairHierarchy::trace_wake(FairTask& task) {
    if (traced_ && traced_->owner_)
        traced_->owner_->traced_wake_ = nullptr;
    traced_ = &task;
    task.owner_->trace_wake(task);
}

void FairHierarchy::trace_realtime(uint64_t now) {
    if (traced_) {
        traced_->owner_->trace_realtime(now);
        traced_ = nullptr;
    }
}
#endif

}
