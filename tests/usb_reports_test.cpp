#include <kernel/usb/reports.hpp>
#include <cassert>
#include <cstdio>
#include <memory>
using namespace kernel::usb::runtime;

int main() {
    auto registry = std::make_unique<Registry>();
    Description description;
    description.report_bytes = 4;
    description.packet_bytes = 8;
    description.descriptor[0] = 0xa5;
    Handle first, second;
    Event event;
    assert(registry->publish(0, description, first));
    assert(registry->pending() && registry->next(event) && event.kind == EventKind::attached);
    uint8_t bytes[8]{1, 2, 3};
    assert(!registry->report(first, bytes, 9));
    assert(registry->report(first, bytes, 8));
    bytes[0] = 7;
    assert(registry->next(event) && event.data[0] == 1 && !registry->pending());
    assert(registry->withdraw(first) && !registry->describe(first, description));
    assert(registry->publish(0, description, second) && second.generation > first.generation);
    assert(!registry->report(first, bytes, 8) && !registry->withdraw(first));
    assert(registry->next(event) && event.kind == EventKind::detached &&
           event.handle.generation == first.generation);
    assert(registry->next(event) && event.kind == EventKind::attached &&
           event.handle.generation == second.generation);
    const auto sequence = event.sequence;
    for (unsigned i = 0; i < 65; ++i)
        assert(registry->report(second, bytes, 8));
    assert(registry->next(event) && event.kind == EventKind::lost && event.sequence > sequence + 1);
    assert(registry->next(event) && event.kind == EventKind::report && !registry->pending());
    unsigned cursor = 0;
    assert(registry->next_interface(cursor, description) &&
           description.handle.generation == second.generation);
    assert(!registry->next_interface(cursor, description));
    assert(registry->describe(second, description) && description.descriptor[0] == 0xa5);
    Handle rejected;
    description.packet_bytes = 0;
    assert(!registry->publish(1, description, rejected) && !rejected.generation);
    assert(!registry->publish(max_interfaces, description, rejected));
    puts(
        "PASS: USB generations, immutable report copies, stale handles and overflow resynchronization");
}
