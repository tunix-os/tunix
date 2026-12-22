// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/block_observation.hpp>
#include <kernel/spinlock.hpp>
#include <kernel/device_tree.hpp>

namespace kernel::block::observation {
namespace {
constinit SpinLock lock;
}

uint64_t publish(const Device& device, const partition::Catalog& catalog, bool writable) {
    unsigned index = 0;
    while (index < device_count() && block::device(index) != &device)
        ++index;
    if (index == device_count())
        return 0;
    OwnedArray<tunix_partition_record> prepared;
    if (!prepared.ensure(catalog.count))
        return 0;
    LockedIrq guard(lock);
    return registry.publish(index, device.geometry, catalog, prepared, writable);
}

bool retain(uint64_t lease) {
    LockedIrq guard(lock);
    return registry.retain(lease);
}

void withdraw(uint64_t lease) {
    if (!lease)
        return;
    OwnedArray<tunix_partition_record> retired;
    LockedIrq guard(lock);
    registry.withdraw(lease, retired);
}

uint64_t select(uint64_t lease, const partition::Entry& entry) {
    LockedIrq guard(lock);
    return registry.select(lease, entry);
}

void unselect(uint64_t id) {
    if (!id)
        return;
    LockedIrq guard(lock);
    registry.unselect(id);
}

MountedPartition filesystem(uint64_t id, unsigned type, uint64_t device) {
    if (!id)
        return {};
    LockedIrq guard(lock);
    return registry.filesystem(id, type, device);
}

void mounted(MountedPartition source, bool attached, bool root) {
    if (!source.observation)
        return;
    LockedIrq guard(lock);
    registry.mounted(source.observation, attached, root);
}

void failed(uint64_t lease) {
    if (!lease)
        return;
    LockedIrq guard(lock);
    registry.failed(lease);
}

void disconnect(const Device& device) {
    devtree::disk_removed(device);
    const auto count = device_count();
    for (unsigned i = 0; i < count; ++i)
        if (block::device(i) == &device) {
            LockedIrq guard(lock);
            registry.disconnect(i);
            return;
        }
}

long query(struct tunix_hardware_query& out) {
    LockedIrq guard(lock);
    return registry.query(out, device_count());
}
}
