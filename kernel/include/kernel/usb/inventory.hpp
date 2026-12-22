// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/hardware_info.h>
#include <tunix/abi.h>
#include <kernel/object_index.hpp>

namespace kernel::usb::inventory {
// Externally serialized copied metadata. Identities and generations never wrap;
// exhausting either closes publication instead of making old IDs refer to peers.
class Registry {
public:
    struct Entry {
        tunix_usb_record record{};
        ObjectNode index;
    };

    struct Controller {
        Entry* entries = nullptr;
        unsigned slots = 0;
        bool active = false, ready = false;
    };

    /// Bind zero-initialized, boot-long storage once, before publishing devices.
    bool configure(Controller* storage, unsigned count) {
        if (controllers_ || !storage || !count || !advance())
            return false;
        controllers_ = storage;
        count_ = count;
        return true;
    }

    bool provision(unsigned id, Entry* entries, unsigned slots) {
        if (id >= count_ || !slots || !entries || controllers_[id].entries || !advance())
            return false;
        controllers_[id].entries = entries;
        controllers_[id].slots = slots;
        return true;
    }

    bool controller(unsigned id, bool ready) {
        if (id >= count_ || !advance())
            return false;
        auto& c = controllers_[id];
        if (!c.active)
            ++active_;
        if (ready != c.ready) {
            if (ready)
                ++ready_;
            else
                --ready_;
        }
        c.active = true;
        c.ready = ready;
        return true;
    }

    uint64_t publish(tunix_usb_record value) {
        if (value.controller >= count_ || !value.root_port || !value.slot ||
            next_id_ == UINT64_MAX || active_devices_.count() == UINT32_MAX)
            return 0;
        auto& controller = controllers_[value.controller];
        if (!controller.active || value.slot > controller.slots)
            return 0;
        auto& entry = controller.entries[value.slot - 1];
        if (entry.record.identity || !advance())
            return 0;
        value.identity = ++next_id_;
        value.reserved = 0;
        entry.record = value;
        active_devices_.insert(entry.index, value.identity, &entry);
        return value.identity;
    }

    bool update(uint64_t id, uint32_t flags) {
        auto* entry = find(id);
        if (!entry || !advance())
            return false;
        entry->record.flags = flags;
        return true;
    }

    bool withdraw(uint64_t id) {
        auto* entry = find(id);
        if (!entry || !advance())
            return false;
        active_devices_.remove(entry->index);
        entry->record = {};
        return true;
    }

    long query(struct tunix_hardware_query& out) const {
        if (out.cursor > next_id_ || (!out.generation && out.cursor))
            return -TU_EINVAL;
        if (out.generation && out.generation != generation_)
            return -TU_EAGAIN;
        const auto cursor = out.cursor;
        out = {};
        out.version = TU_HARDWARE_VERSION;
        out.bytes = sizeof(out);
        out.kind = TU_HARDWARE_USB;
        out.generation = generation_;
        out.cursor = cursor;
        out.status = !active_                          ? TU_HARDWARE_UNAVAILABLE
                     : ready_ != active_ || exhausted_ ? TU_HARDWARE_PARTIAL
                                                       : TU_HARDWARE_COMPLETE;
        out.total = active_devices_.count();
        // Resume after a device identity. Sparse slots and empty controllers
        // never extend the IRQ-masked section used to copy one query page.
        while (out.count < TU_HARDWARE_BATCH) {
            auto* node =
                active_devices_.lower_bound(static_cast<unsigned __int128>(out.cursor) + 1);
            if (!node)
                break;
            const auto& record = static_cast<Entry*>(node->object)->record;
            out.records.usb[out.count++] = record;
            out.cursor = record.identity;
        }
        return 0;
    }

private:
    bool advance() {
        if (generation_ == UINT64_MAX) {
            exhausted_ = true;
            return false;
        }
        ++generation_;
        return true;
    }

    Entry* find(uint64_t id) {
        const auto* node = active_devices_.find(id);
        return node ? static_cast<Entry*>(node->object) : nullptr;
    }

    Controller* controllers_ = nullptr;
    ObjectIndex active_devices_;
    unsigned count_ = 0;
    uint64_t generation_ = 1, next_id_ = 0;
    unsigned active_ = 0, ready_ = 0;
    bool exhausted_ = false;
};

// All calls are ordinary-thread control-plane operations; locks cover bounded
// copies only. No allocation, transport control, waiting, or user copy under lock.
bool configure(unsigned controllers);
bool provision(unsigned controller, unsigned slots);
bool controller(unsigned, bool ready);
uint64_t publish(tunix_usb_record);
bool update(uint64_t identity, uint32_t flags);
bool withdraw(uint64_t identity);
long query(struct tunix_hardware_query&);
}
