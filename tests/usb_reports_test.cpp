// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/reports.hpp>
#include <cassert>
#include <cstdio>
#include <memory>
using namespace kernel::usb::runtime;

int main() {
    auto registry = std::make_unique<Registry>();
    Interface entry;
    Description description;
    description.report_bytes = 4;
    description.packet_bytes = 8;
    description.descriptor[0] = 0xa5;
    entry.description = description;
    Handle first, second;
    Event event;
    assert(registry->publish(0, entry, first));
    assert(registry->pending() && registry->next(event) && event.kind == EventKind::attached);
    uint8_t bytes[8]{1, 2, 3};
    assert(!registry->report(first, bytes, 9));
    assert(registry->report(first, bytes, 8));
    bytes[0] = 7;
    assert(registry->next(event) && event.data()[0] == 1 && !registry->pending());
    assert(registry->withdraw(first) && !registry->describe(first, description));
    assert(registry->publish(0, entry, second) && second.generation > first.generation);
    assert(!registry->report(first, bytes, 8) && !registry->withdraw(first));
    assert(registry->next(event) && event.kind == EventKind::detached &&
           event.handle.generation == first.generation);
    assert(registry->next(event) && event.kind == EventKind::attached &&
           event.handle.generation == second.generation);
    auto blocks = std::make_unique<EventBlock[]>(16);
    size_t used = 0;
    auto report = [&](Handle source) {
        if (registry->needs_block()) {
            assert(used < 16);
            registry->offer_block(blocks[used++]);
        }
        return registry->report(source, bytes, 8);
    };
    const auto sequence = event.sequence;
    for (unsigned i = 0; i < 65; ++i)
        assert(report(second));
    assert(registry->next(event) && event.kind == EventKind::lost && event.sequence > sequence + 1);
    assert(registry->next(event) && event.kind == EventKind::report && !registry->pending());
    unsigned cursor = 0;
    assert(registry->next_interface(cursor, description) &&
           description.handle.generation == second.generation);
    assert(!registry->next_interface(cursor, description));
    assert(registry->describe(second, description) && description.descriptor[0] == 0xa5);
    Interface distant{{}, description};
    Handle far;
    assert(registry->publish(4096, distant, far));
    assert(registry->next_interface(cursor, description) && description.handle.index == 4096);
    assert(registry->next(event) && event.kind == EventKind::attached);
    for (unsigned i = 0; i < 120; ++i) {
        bytes[0] = i;
        assert(report(i % 2 ? far : second));
    }
    for (unsigned i = 0; i < 120; ++i)
        assert(registry->next(event) && event.kind == EventKind::report && event.data()[0] == i);
    assert(!registry->pending());
    assert(registry->withdraw(far) == &distant);
    // Occupied index zero belongs to another interface. Automatic USB identity
    // selection must skip it even when devices share the same controller.
    assert(registry->publish_usb(distant, far) && far.index == 1);
    assert(registry->withdraw(far) == &distant);
    // Force a mid-block reset after consuming part of the embedded head.
    registry->discard_events();
    for (unsigned i = 0; i < 48; ++i)
        assert(report(second));
    for (unsigned i = 0; i < 19; ++i)
        assert(registry->next(event));
    registry->discard_events();
    assert(!registry->pending());
    bool returned[16]{};
    size_t released = 0;
    for (auto* p = registry->retired_events().blocks; p; p = p->next) {
        assert(p >= blocks.get() && p < blocks.get() + used);
        const auto index = p - blocks.get();
        assert(!returned[index]);
        returned[index] = true;
        ++released;
    }
    assert(released <= used && used - released <= 1); // At most one cached spare.
    // Memory pressure at a growth boundary uses the same ordered loss
    // signal as budget exhaustion. No backing is needed to publish it.
    while (!registry->needs_block())
        assert(registry->report(second, bytes, 8));
    assert(registry->report(second, bytes, 8));
    assert(registry->next(event) && event.kind == EventKind::lost);
    assert(registry->next(event) && event.kind == EventKind::report);
    assert(!registry->next(event));
    Handle rejected;
    entry.description.packet_bytes = 0;
    assert(!registry->publish(1, entry, rejected) && !rejected.generation);
    assert(!registry->publish(UINT32_MAX, distant, rejected));

    Interface large;
    large.description.report_bytes = 4;
    large.description.packet_bytes = 4097;
    assert(registry->publish_usb(large, far) && registry->next(event));
    const auto large_report = [] {
        auto* payload = new (::operator new(sizeof(ReportPayload) + 4097)) ReportPayload;
        payload->data()[4096] = 0x5a;
        return payload;
    };
    auto* captured = large_report();
    assert(registry->report(far, captured->data(), 4097, captured));
    assert(registry->next(event, 1024) == Fetch::short_buffer && event.bytes == 4097);
    assert(registry->pending() && registry->next(event, 4097) == Fetch::found);
    assert(event.payload == captured && event.data()[4096] == 0x5a && !registry->pending());
    ::operator delete(captured);
    event.payload = nullptr;

    captured = large_report();
    assert(registry->report(far, captured->data(), 4097, captured));
    // Allocation failure emits loss and detaches the embedded head's payload.
    assert(registry->report(far, bytes, 4097));
    auto retired = registry->retired_events();
    assert(retired.payloads == captured && !captured->next);
    ::operator delete(captured);
    assert(registry->next(event) && event.kind == EventKind::lost && !registry->pending());
    assert(registry->withdraw(far) == &large);
    puts(
        "PASS: USB generations, immutable report copies, stale handles and overflow resynchronization");
}
