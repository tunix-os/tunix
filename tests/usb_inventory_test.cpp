#include <kernel/usb/inventory.hpp>
#include <cassert>

using namespace kernel::usb::inventory;

int main() {
    Registry registry;
    struct tunix_hardware_query q{};
    assert(!registry.query(q) && !q.total && q.status == TU_HARDWARE_UNAVAILABLE);
    assert(registry.controller(0, false));
    assert(registry.query(q) == -TU_EAGAIN);
    q = {};
    assert(!registry.query(q) && q.status == TU_HARDWARE_PARTIAL);
    tunix_usb_record record{};
    record.slot = 1;
    record.root_port = 2;
    record.vendor = 0x1234;
    record.flags = TU_USB_DESCRIPTOR;
    const auto first = registry.publish(record);
    assert(first && !registry.publish(record));
    assert(registry.controller(0, true));
    q = {};
    assert(!registry.query(q) && q.status == TU_HARDWARE_COMPLETE && q.total == 1);
    assert(q.records.usb[0].identity == first && q.records.usb[0].vendor == 0x1234);
    assert(registry.update(first, TU_USB_DESCRIPTOR | TU_USB_READY));
    assert(registry.query(q) == -TU_EAGAIN);
    assert(registry.withdraw(first) && !registry.withdraw(first));
    const auto second = registry.publish(record);
    assert(second > first && !registry.update(first, TU_USB_RETAINED));
    for (unsigned controller = 0; controller < Registry::controllers; ++controller) {
        assert(registry.controller(controller, true));
        for (unsigned slot = 1; slot <= Registry::slots; ++slot) {
            if (!controller && slot == 1)
                continue;
            record.controller = controller;
            record.slot = slot;
            assert(registry.publish(record));
        }
    }
    q = {};
    unsigned seen = 0;
    do {
        assert(!registry.query(q) && q.total == Registry::capacity);
        seen += q.count;
    } while (q.count);
    assert(seen == Registry::capacity);
    q.cursor = Registry::capacity + 1;
    assert(registry.query(q) == -TU_EINVAL);
    assert(registry.controller(1, false));
    q = {};
    assert(!registry.query(q) && q.status == TU_HARDWARE_PARTIAL);
}
