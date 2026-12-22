// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/object_index.hpp>
#include <kernel/device_catalog.hpp>
#include <stddef.h>
#include <stdint.h>
#include <tunix/internal/hid_limits.hpp>

namespace kernel::usb::runtime {
// Keep one cursor value for end-of-enumeration and one identity for PS/2.
constexpr unsigned ps2_index = UINT32_MAX - 1;
constexpr unsigned descriptor_capacity = tunix::hid::descriptor_bytes;

struct Handle {
    uint32_t index = 0;
    uint64_t generation = 0;
};

struct OutputRoute {
    unsigned controller = 0;
    uint8_t slot = 0, hid = 0;
    bool interrupt = false;
};

struct Description {
    Handle handle;
    uint8_t number = 0, subclass = 0, protocol = 0, endpoint = 0;
    uint16_t report_bytes = 0, packet_bytes = 0, output_bytes = 0;
    uint8_t descriptor[descriptor_capacity]{};
};
enum class EventKind : uint8_t { attached, report, detached, lost };
enum class Fetch { found, empty, short_buffer };

/// Payloads above the inline size have one allocation with trailing bytes.
struct ReportPayload {
    ReportPayload* next = nullptr; ///< Owned by a retirement chain after withdrawal.

    uint8_t* data() {
        return reinterpret_cast<uint8_t*>(this + 1);
    }
};

struct Event {
    static constexpr size_t inline_bytes = 64;
    Handle handle;
    uint64_t sequence = 0;
    EventKind kind = EventKind::lost;
    uint16_t bytes = 0;
    ReportPayload* payload = nullptr;
    uint8_t small[inline_bytes]{};

    const uint8_t* data() const {
        return payload ? payload->data() : small;
    }
};

// External serialization protects mutation and snapshots. Only pending() is
// safe without that serialization, for a wait predicate paired with a wakeup.
struct Interface {
    ObjectNode node;
    Description description;
    unsigned outstanding_outputs = 0;
    OutputRoute route{}; ///< Kernel-owned routing, independent of the public handle.
    devtree::Entry tree{};
};

// One block is always available to record loss and the triggering event.
struct EventBlock {
    static constexpr size_t entries = 16;
    Event rows[entries]{};
    EventBlock* next = nullptr;
};

/** Storage detached while holding the registry lock. Free it after dropping
 * IRQ exclusion. Payloads still in detached blocks belong to those blocks. */
struct RetiredEvents {
    EventBlock* blocks = nullptr;
    ReportPayload* payloads = nullptr;
};

class Registry {
public:
    constexpr Registry() = default;
    Registry(const Registry&) = delete;
    Registry& operator=(const Registry&) = delete;
    bool publish(unsigned, Interface&, Handle&);
    bool publish_usb(Interface&, Handle&);
    Interface* lookup(Handle) const;
    Interface* withdraw(Handle);
    /// On success an optional large payload transfers to the event queue.
    bool report(Handle, const uint8_t*, size_t, ReportPayload* = nullptr);
    bool describe(Handle, Description&) const;
    bool next_interface(unsigned&, Description&) const;
    /// On short_buffer returns the required bytes and leaves the event queued.
    Fetch next(Event&, size_t capacity);

    bool next(Event& event) {
        return next(event, tunix::hid::report_bytes) == Fetch::found;
    }

    bool live(Handle) const;

    uint64_t last_sequence() const {
        return sequence_;
    }

    void discard_events();

    bool needs_block() const {
        return last_ && write_ == EventBlock::entries && !spare_;
    }

    void offer_block(EventBlock& block);
    RetiredEvents retired_events();

    bool pending() const {
        return __atomic_load_n(&count_, __ATOMIC_ACQUIRE) != 0;
    }

private:
    static constexpr size_t events_per_interface = 64;
    ObjectIndex interfaces_;
    unsigned next_usb_index_ = 0;
    EventBlock initial_{};
    EventBlock *first_ = nullptr, *last_ = nullptr, *spare_ = nullptr, *retired_ = nullptr;
    ReportPayload* retired_payloads_ = nullptr;
    size_t read_ = 0, write_ = 0, count_ = 0;
    void recycle(EventBlock&);
    void append(Event&);
    uint64_t generation_ = 0, sequence_ = 0;
    bool enqueue(Event&);
};
}
