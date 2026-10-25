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

size_t ownership_reservations() {
    LockedIrq guard(lock);
    return ledger.count();
}
}
