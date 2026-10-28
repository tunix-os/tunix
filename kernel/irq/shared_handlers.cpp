#include <kernel/irq_shared.hpp>

namespace kernel::irq {
SharedHandlers::Entry* SharedHandlers::find(SharedMember member) {
    if (member.slot >= 8 || !member.generation)
        return nullptr;
    auto& entry = entries_[member.slot];
    return entry.handler && entry.generation == member.generation ? &entry : nullptr;
}

bool SharedHandlers::bind(SharedHandler handler, void* context, SharedMember& member) {
    if (!handler)
        return false;
    for (unsigned i = 0; i < 8; ++i) {
        auto& entry = entries_[i];
        if (!entry.handler && entry.generation != UINT32_MAX) {
            entry = {handler, context, entry.generation + 1, false};
            member = {entry.generation, uint8_t(i)};
            return true;
        }
    }
    return false;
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
    entry->handler = nullptr;
    entry->context = nullptr;
    entry->enabled = false;
    return true;
}

unsigned SharedHandlers::dispatch() {
    unsigned claimed = 0;
    for (auto& entry : entries_) {
        if (entry.handler && entry.enabled)
            claimed += entry.handler(entry.context);
    }
    return claimed;
}

unsigned SharedHandlers::members() const {
    unsigned count = 0;
    for (const auto& entry : entries_)
        count += entry.handler != nullptr;
    return count;
}

unsigned SharedHandlers::enabled() const {
    unsigned count = 0;
    for (const auto& entry : entries_)
        count += entry.handler && entry.enabled;
    return count;
}
}
