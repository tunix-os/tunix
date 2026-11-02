#include <kernel/usb/inventory.hpp>
#include <kernel/spinlock.hpp>

namespace kernel::usb::inventory {
namespace {
constinit Registry registry;
constinit SpinLock lock;
}

bool controller(unsigned id, bool ready) {
    LockedIrq guard(lock);
    return registry.controller(id, ready);
}

uint64_t publish(tunix_usb_record record) {
    LockedIrq guard(lock);
    return registry.publish(record);
}

bool update(uint64_t id, uint32_t flags) {
    LockedIrq guard(lock);
    return registry.update(id, flags);
}

bool withdraw(uint64_t id) {
    LockedIrq guard(lock);
    return registry.withdraw(id);
}

long query(struct tunix_hardware_query& out) {
    LockedIrq guard(lock);
    return registry.query(out);
}
}
