// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/usb/inventory.hpp>
#include <kernel/spinlock.hpp>
#include <kernel/heap.hpp>
#include <new>

namespace kernel::usb::inventory {
namespace {
constinit Registry registry;
constinit SpinLock lock;
}

bool configure(unsigned count) {
    if (!count)
        return true;
    using Controller = Registry::Controller;
    auto* backing = memory::allocate_zeroed(count, sizeof(Controller), alignof(Controller));
    if (!backing)
        return false;
    auto* storage = new (backing) Controller[count]{};
    {
        LockedIrq guard(lock);
        if (registry.configure(storage, count))
            return true;
    }
    memory::deallocate(backing);
    return false;
}

bool provision(unsigned id, unsigned slots) {
    using Entry = Registry::Entry;
    auto* storage = memory::allocate_zeroed(slots, sizeof(Entry), alignof(Entry));
    if (!storage)
        return false;
    auto* entries = new (storage) Entry[slots]{};
    {
        LockedIrq guard(lock);
        if (registry.provision(id, entries, slots))
            return true;
    }
    memory::deallocate(entries);
    return false;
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
