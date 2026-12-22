// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/irq_shared.hpp>

namespace kernel::irq {
SharedHandlers::Entry* SharedHandlers::find(SharedMember member) {
    auto* entry = member.generation ? entries_.find(member.slot) : nullptr;
    return entry && entry->handler && entry->generation == member.generation ? entry : nullptr;
}

bool SharedHandlers::prepare() {
    if (free_)
        return true;
    auto* entry = entries_.prepare(allocated_);
    if (!entry)
        return false;
    entry->slot = allocated_++;
    free_ = entry;
    return true;
}

bool SharedHandlers::bind(SharedHandler handler, void* context, SharedMember& member) {
    auto* entry = free_;
    if (!handler || !entry)
        return false;
    free_ = entry->next;
    entry->next = active_;
    entry->previous = nullptr;
    if (active_)
        active_->previous = entry;
    active_ = entry;
    entry->handler = handler;
    entry->context = context;
    member = {++entry->generation, entry->slot};
    return true;
}

bool SharedHandlers::enable(SharedMember member, bool value) {
    auto* entry = find(member);
    if (!entry)
        return false;
    entry->enabled = value;
    return true;
}

bool SharedHandlers::remove(SharedMember member) {
    auto* entry = find(member);
    if (!entry)
        return false;
    if (entry->previous)
        entry->previous->next = entry->next;
    else
        active_ = entry->next;
    if (entry->next)
        entry->next->previous = entry->previous;
    if (entry->generation < UINT32_MAX) {
        entry->next = free_;
        free_ = entry;
    }
    entry->handler = nullptr;
    entry->context = nullptr;
    entry->enabled = false;
    return true;
}

unsigned SharedHandlers::dispatch() {
    unsigned claimed = 0;
    for (auto* entry = active_; entry; entry = entry->next) {
        if (entry->enabled)
            claimed += entry->handler(entry->context);
    }
    return claimed;
}

unsigned SharedHandlers::members() const {
    unsigned count = 0;
    for (auto* entry = active_; entry; entry = entry->next)
        ++count;
    return count;
}

unsigned SharedHandlers::enabled() const {
    unsigned count = 0;
    for (auto* entry = active_; entry; entry = entry->next)
        count += entry->enabled;
    return count;
}
}
