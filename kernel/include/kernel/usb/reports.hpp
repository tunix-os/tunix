#pragma once
#include <stddef.h>
#include <stdint.h>

namespace kernel::usb::runtime {
constexpr unsigned max_interfaces = 65, report_capacity = 1024, descriptor_capacity = 4096;

struct Handle {
    uint32_t index = 0;
    uint64_t generation = 0;
};

struct Description {
    Handle handle;
    uint8_t number = 0, subclass = 0, protocol = 0, endpoint = 0;
    uint16_t report_bytes = 0, packet_bytes = 0;
    uint8_t descriptor[descriptor_capacity]{};
};
enum class EventKind : uint8_t { attached, report, detached, lost };

struct Event {
    Handle handle;
    uint64_t sequence = 0;
    EventKind kind = EventKind::lost;
    uint16_t bytes = 0;
    uint8_t data[report_capacity]{};
};

// External serialization protects mutation and snapshots. Only pending() is
// safe without that serialization, for a wait predicate paired with a wakeup.
class Registry {
public:
    constexpr Registry() = default;
    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;
    bool publish(unsigned, const Description&, Handle&);
    bool withdraw(Handle);
    bool report(Handle, const uint8_t*, size_t);
    bool describe(Handle, Description&) const;
    bool next_interface(unsigned&, Description&) const;
    bool next(Event&);
    bool live(Handle) const;
    uint64_t last_sequence() const { return sequence_; }
    void discard_events() { head_ = 0; __atomic_store_n(&count_, 0u, __ATOMIC_RELEASE); }

    bool pending() const {
        return __atomic_load_n(&count_, __ATOMIC_ACQUIRE) != 0;
    }

private:
    static constexpr unsigned capacity = 64;
    Description descriptions_[max_interfaces]{};
    bool active_[max_interfaces]{};
    Event events_[capacity]{};
    unsigned head_ = 0, count_ = 0;
    uint64_t generation_ = 0, sequence_ = 0;
    bool enqueue(Event);
};
}
