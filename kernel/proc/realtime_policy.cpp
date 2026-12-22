// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/realtime_policy.hpp>

namespace kernel::sched {
namespace {
bool valid(RealtimePolicy policy, unsigned priority) {
    return priority >= RealtimeEntity::min_priority && priority <= RealtimeEntity::max_priority &&
           (policy == RealtimePolicy::fifo || policy == RealtimePolicy::round_robin);
}
}

bool RealtimeEntity::configure(RealtimePolicy policy, unsigned priority) {
    if (owner_ || !valid(policy, priority))
        return false;
    if (policy_ != policy)
        renew();
    policy_ = policy;
    priority_ = priority;
    return true;
}

bool RealtimeEntity::deactivate() {
    if (owner_)
        return false;
    priority_ = 0;
    renew();
    return true;
}

uint64_t RealtimeEntity::rotation_after(uint64_t quantum) const {
    if (policy_ != RealtimePolicy::round_robin)
        return UINT64_MAX;
    return consumed_ < quantum ? quantum - consumed_ : 0;
}

bool RealtimeEntity::charge(uint64_t elapsed, uint64_t quantum) {
    if (policy_ != RealtimePolicy::round_robin)
        return false;
    const auto remaining = rotation_after(quantum);
    consumed_ += elapsed < remaining ? elapsed : remaining;
    return consumed_ >= quantum;
}

bool RealtimeQueue::insert(RealtimeEntity& entity, RealtimeEnqueue where) {
    if (entity.owner_ || !entity.priority_)
        return false;
    auto& band = bands_[entity.priority_];
    if (where == RealtimeEnqueue::resume) {
        entity.next_ = band.head;
        if (band.head)
            band.head->previous_ = &entity;
        else
            band.tail = &entity;
        band.head = &entity;
    } else {
        entity.previous_ = band.tail;
        if (band.tail)
            band.tail->next_ = &entity;
        else
            band.head = &entity;
        band.tail = &entity;
    }

    entity.owner_ = this;
    bitmap(entity.priority_) |= uint64_t(1) << (entity.priority_ % 64);
    return true;
}

bool RealtimeQueue::remove(RealtimeEntity& entity) {
    if (entity.owner_ != this)
        return false;
    auto& band = bands_[entity.priority_];
    if (entity.previous_)
        entity.previous_->next_ = entity.next_;
    else
        band.head = entity.next_;
    if (entity.next_)
        entity.next_->previous_ = entity.previous_;
    else
        band.tail = entity.previous_;
    if (!band.head)
        bitmap(entity.priority_) &= ~(uint64_t(1) << (entity.priority_ % 64));

    entity.owner_ = nullptr;
    entity.previous_ = entity.next_ = nullptr;
    return true;
}

bool RealtimeQueue::change(RealtimeEntity& entity, RealtimePolicy policy, unsigned priority,
                           RealtimeChange change) {
    if (entity.owner_ != this || !valid(policy, priority))
        return false;
    auto where = RealtimeEnqueue::tail;
    if (change != RealtimeChange::policy_and_priority) {
        const bool policy_changed = policy != entity.policy_;
        if (policy_changed && change == RealtimeChange::priority_only)
            return false;
        if (priority == entity.priority_) {
            if (policy_changed) {
                entity.policy_ = policy;
                entity.renew();
            }
            return true;
        }
        if (priority < entity.priority_)
            where = RealtimeEnqueue::resume;
    }
    remove(entity);
    entity.configure(policy, priority);
    return insert(entity, where);
}

unsigned RealtimeQueue::highest() const {
    if (high_)
        return 127 - __builtin_clzll(high_);
    return low_ ? 63 - __builtin_clzll(low_) : 0;
}

RealtimeEntity* RealtimeQueue::first() const {
    return bands_[highest()].head;
}

RealtimeEntity* RealtimeQueue::take() {
    auto* entity = first();
    if (entity)
        remove(*entity);
    return entity;
}

RealtimeDecision realtime_decision(const RealtimeQueue& queue, const RealtimeEntity* current,
                                   uint64_t quantum) {
    const auto ready = queue.highest();
    const auto running = current ? current->priority() : 0;
    if (ready > running)
        return {true, 0};
    if (current && ready == running && ready) {
        const auto delay = current->rotation_after(quantum);
        return {delay == 0, delay};
    }
    return {};
}

void RealtimeBudget::refresh(uint64_t now) {
    if (now - window_ >= period_ns) {
        window_ = now - now % period_ns;
        used_ = 0;
    }
}

void RealtimeBudget::charge(uint64_t start, uint64_t now) {
    refresh(now);
    const auto elapsed = now - (start < window_ ? window_ : start);
    const auto remaining = runtime_ns - used_;
    used_ += elapsed < remaining ? elapsed : remaining;
}

uint64_t RealtimeBudget::exhaust_after(uint64_t now) const {
    const auto remaining = runtime_ns - used_;
    const auto until_refill = replenish_after(now);
    return remaining < until_refill ? remaining : until_refill + runtime_ns;
}
}
