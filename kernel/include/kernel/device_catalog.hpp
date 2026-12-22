// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/object_index.hpp>
#include <tunix/device_manager.h>
#include <tunix/abi.h>

namespace kernel::devtree {
/** Membership storage belongs to the publishing subsystem. It must stay
 * stable until removal returns, even when the hardware slot is reusable. */
struct Entry {
    ObjectNode link;
    tunix_device_record record{};
};

/** One admission sequence covers membership, changes, and subscriptions.
 * Owner holds the catalog lock. No allocation or wakeup in this class.
 * Per-kind indexes make a quiet subscriber independent of unrelated churn. */
class Catalog {
public:
    struct Slot {
        ObjectNode link;
        Slot* next = nullptr;
        tunix_device_event event{};
    };

    uint64_t sequence() const {
        return sequence_;
    }

    size_t count() const {
        return live_.count();
    }

    const Entry* after(uint64_t cursor) const {
        const auto* link = live_.lower_bound(static_cast<unsigned __int128>(cursor) + 1);
        return link ? static_cast<Entry*>(link->object) : nullptr;
    }

    Entry* find(uint64_t id) const {
        const auto* link = live_.find(id);
        return link ? static_cast<Entry*>(link->object) : nullptr;
    }

    uint64_t insert(Entry& entry, const tunix_device_record& value) {
        if (!value.kind || value.kind >= TU_DEV_POLICY || entry.record.id ||
            (value.parent && !find(value.parent)) || sequence_ == UINT64_MAX)
            return 0;
        // The add sequence is also the identity. A recycled slot can never
        // become the target of an older event or an open device descriptor.
        entry.record = value;
        entry.record.id = sequence_ + 1;
        live_.insert(entry.link, entry.record.id, &entry);
        publish(entry.record, TU_DEV_ADD);
        return entry.record.id;
    }

    void remove(Entry& entry) {
        if (entry.record.id && live_.remove(entry.link)) {
            publish(entry.record, TU_DEV_REMOVE);
            entry.record = {};
        }
    }

    void notify(Entry& entry, unsigned action) {
        if (entry.record.id)
            publish(entry.record, action);
    }

    uint64_t reload() {
        tunix_device_record marker{};
        marker.kind = TU_DEV_POLICY;
        publish(marker, TU_DEV_RELOAD);
        return sequence_;
    }

    /// Add already-linked spare records in constant time, outside the hot path.
    void extend(Slot* first, Slot* last) {
        last->next = spare_;
        spare_ = first;
    }

    /// Only after the final subscriber detaches. The caller retires the storage.
    void forget() {
        first_ = last_ = spare_ = nullptr;
        for (auto& stream : streams_)
            stream = {};
    }

    /// 1 for an event, 0 if caught up, EOVERFLOW until a fresh snapshot.
    long next(uint64_t cursor, uint32_t kinds, tunix_device_event* out) const {
        if (exhausted_)
            return -TU_EOVERFLOW;
        if (cursor == sequence_)
            return 0;
        const Slot* best = nullptr;
        for (unsigned kind = 1; kind < TU_DEV_KIND_END; ++kind) {
            if (kinds && !(kinds & TU_DEV_MASK(kind)))
                continue;
            const auto& stream = streams_[kind];
            if (cursor < stream.lost)
                return -TU_EOVERFLOW;
            const auto* link =
                stream.pending.lower_bound(static_cast<unsigned __int128>(cursor) + 1);
            if (link && (!best || link->key < best->link.key))
                best = static_cast<const Slot*>(link->object);
        }
        if (best && out)
            *out = best->event;
        return best ? 1 : 0;
    }

    bool exhausted() const {
        return exhausted_;
    }

private:
    void publish(tunix_device_record& record, unsigned action) {
        if (sequence_ == UINT64_MAX) {
            exhausted_ = true;
            return;
        }
        record.sequence = ++sequence_;
        Slot* slot = spare_;
        if (slot) {
            spare_ = slot->next;
        } else {
            slot = first_;
            if (!slot)
                return; // No watch has been opened.
            first_ = slot->next;
            if (!first_)
                last_ = nullptr;
            auto& previous = streams_[slot->event.device.kind];
            previous.lost = slot->event.device.sequence;
            previous.pending.remove(slot->link);
        }
        slot->event = {TUNIX_DEVICE_MANAGER_VERSION, action, record};
        streams_[record.kind].pending.insert(slot->link, record.sequence, slot);
        slot->next = nullptr;
        if (last_)
            last_->next = slot;
        else
            first_ = slot;
        last_ = slot;
    }

    struct Stream {
        ObjectIndex pending;
        uint64_t lost = 0;
    };

    Stream streams_[TU_DEV_KIND_END]{};
    ObjectIndex live_;
    Slot *first_ = nullptr, *last_ = nullptr, *spare_ = nullptr;
    uint64_t sequence_ = 1;
    bool exhausted_ = false;
};
}
