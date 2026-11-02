#pragma once
#include <tunix/hardware_info.h>
#include <tunix/abi.h>

namespace kernel::usb::inventory {
// Externally serialized copied metadata. Identities and generations never wrap;
// exhausting either closes publication instead of making old IDs refer to peers.
// Capacity matches two managed xHCI controllers with eight slots each.
class Registry {
public:
    static constexpr unsigned controllers = 2, slots = 8, capacity = controllers * slots;

    bool controller(unsigned id, bool ready) {
        if (id >= controllers || !advance())
            return false;
        active_ |= 1u << id;
        if (ready)
            ready_ |= 1u << id;
        else
            ready_ &= ~(1u << id);
        return true;
    }

    uint64_t publish(tunix_usb_record value) {
        if (value.controller >= controllers || !value.slot || value.slot > slots ||
            !value.root_port || next_id_ == UINT64_MAX)
            return 0;
        auto& entry = entries_[value.controller * slots + value.slot - 1];
        if (entry.identity || !advance())
            return 0;
        value.identity = ++next_id_;
        value.reserved = 0;
        entry = value;
        return value.identity;
    }

    bool update(uint64_t id, uint32_t flags) {
        for (auto& entry : entries_)
            if (id && entry.identity == id) {
                if (!advance())
                    return false;
                entry.flags = flags;
                return true;
            }
        return false;
    }

    bool withdraw(uint64_t id) {
        for (auto& entry : entries_)
            if (id && entry.identity == id) {
                if (!advance())
                    return false;
                entry = {};
                return true;
            }
        return false;
    }

    long query(struct tunix_hardware_query& out) const {
        if (out.cursor > capacity || (!out.generation && out.cursor))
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
        for (const auto& entry : entries_)
            if (entry.identity)
                ++out.total;
        while (out.cursor < capacity && out.count < TU_HARDWARE_BATCH) {
            const auto& entry = entries_[out.cursor++];
            if (entry.identity)
                out.records.usb[out.count++] = entry;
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

    tunix_usb_record entries_[capacity]{};
    uint64_t generation_ = 1, next_id_ = 0;
    unsigned active_ = 0, ready_ = 0;
    bool exhausted_ = false;
};

// All calls are ordinary-thread control-plane operations; locks cover bounded
// copies only. No allocation, transport control, waiting, or user copy under lock.
bool controller(unsigned, bool ready);
uint64_t publish(tunix_usb_record);
bool update(uint64_t identity, uint32_t flags);
bool withdraw(uint64_t identity);
long query(struct tunix_hardware_query&);
}
