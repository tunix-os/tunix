#include <kernel/device_ownership.hpp>
#include <kernel/wait.hpp>

namespace kernel::device {
namespace {
OwnershipLedger ledger;
SpinLock lock;
}

bool reserve_ownership(Space space, Range range, uint64_t owner) {
    LockedIrq guard(lock);
    return ledger.reserve(space, range, owner);
}

bool firmware_resources(Resource* output, size_t capacity, size_t& count) {
    LockedIrq guard(lock);
    return ledger.firmware_resources(output, capacity, count);
}

size_t ownership_reservations() {
    LockedIrq guard(lock);
    return ledger.count();
}
}
