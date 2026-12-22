// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/heap.hpp>
#include <kernel/object_index.hpp>
#include <tunix/cpu_clock.h>
#include <new>
#include <stdint.h>

namespace kernel::account {
/** Process-local weak identities and observation floors. The caller serializes
 * access with the clock mutex, including copying an unpublished fork child.
 * Records never hold task/process references. Tokens never wrap or recycle.
 */
class ClockReferences {
public:
    struct Entry {
        tunix_clock_target target{};
        int32_t id = 0;
        uint64_t observed_ns = 0;
        ObjectNode token_index, target_index;
    };

    static constexpr uint32_t first_token = 16;
    uint32_t next = first_token;

    ClockReferences() = default;
    ClockReferences(const ClockReferences&) = delete;
    ClockReferences& operator=(const ClockReferences&) = delete;

    ~ClockReferences() {
        clear();
    }

    size_t count() const {
        return tokens_.count();
    }

    Entry* get(int32_t id) const {
        return id < int32_t(first_token) ? nullptr : entry(tokens_.find(uint32_t(id)));
    }

    bool observe(int32_t id, uint64_t& value) {
        auto* clock = get(id);
        if (!clock)
            return false;
        // A qualified clock still allows bounded cross-CPU sampling skew.
        if (value < clock->observed_ns)
            value = clock->observed_ns;
        else
            clock->observed_ns = value;
        return true;
    }

    int32_t find(const tunix_clock_target& target) const {
        auto* clock = entry(targets_.find(key(target)));
        return clock ? clock->id : 0;
    }

    int32_t insert(const tunix_clock_target& target) {
        if (auto id = find(target))
            return id;
        if (next > INT32_MAX || !append(target, int32_t(next), 0))
            return 0;
        return int32_t(next++);
    }

    void erase(int32_t id) {
        auto* clock = get(id);
        if (!clock)
            return;
        tokens_.remove(clock->token_index);
        targets_.remove(clock->target_index);
        memory::deallocate(clock);
    }

    /** Reclaim expired weak targets as the live set grows. The threshold
     * controls how often to scan and never rejects a new reference.
     */
    template <class Expired> void sweep(Expired expired, bool force = false) {
        if (!force && count() < sweep_at_)
            return;
        for (auto* item = tokens_.lower_bound(0); item;) {
            auto* clock = entry(item);
            item = tokens_.lower_bound(uint32_t(clock->id) + 1u);
            if (expired(clock->target))
                erase(clock->id);
        }
        const auto live = count();
        sweep_at_ = live >= minimum_sweep ? live * 2 : minimum_sweep;
    }

    /// Copy published records into a fresh child, retaining the token sequence/floors.
    bool clone(const ClockReferences& source) {
        for (auto* item = source.tokens_.lower_bound(0); item;
             item = source.tokens_.lower_bound(item->key + 1)) {
            const auto& clock = *entry(item);
            if (!append(clock.target, clock.id, clock.observed_ns)) {
                clear();
                return false;
            }
        }
        next = source.next;
        sweep_at_ = source.sweep_at_;
        return true;
    }

    /// Final process reclamation has already excluded all readers.
    void clear() {
        while (auto* first = tokens_.lower_bound(0))
            erase(entry(first)->id);
    }

private:
    static constexpr size_t minimum_sweep = 64;
    size_t sweep_at_ = minimum_sweep;
    ObjectIndex tokens_, targets_;

    static unsigned __int128 key(const tunix_clock_target& target) {
        const uint64_t ids = uint64_t(uint32_t(target.pid)) << 32 | uint32_t(target.tid);
        // A thread incarnation is a globally unique kernel identity. Process
        // generations qualify a PID slot and therefore need that PID in the key.
        return (static_cast<unsigned __int128>(ids) << 64) |
               (target.tid ? target.thread_incarnation : target.process_generation);
    }

    static Entry* entry(const ObjectNode* node) {
        return node ? static_cast<Entry*>(node->object) : nullptr;
    }

    bool append(const tunix_clock_target& target, int32_t id, uint64_t observed) {
        auto* storage = memory::allocate(sizeof(Entry), alignof(Entry));
        if (!storage)
            return false;
        auto* clock = new (storage) Entry{target, id, observed, {}, {}};
        if (!tokens_.insert(clock->token_index, uint32_t(id), clock)) {
            memory::deallocate(clock);
            return false;
        }
        if (!targets_.insert(clock->target_index, key(target), clock)) {
            tokens_.remove(clock->token_index);
            memory::deallocate(clock);
            return false;
        }
        return true;
    }
};
}
