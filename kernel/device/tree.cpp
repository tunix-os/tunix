// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "tree_internal.hpp"
#include <kernel/pci.hpp>
#include <kernel/block_device.hpp>
#include <tunix/hardware_info.h>

namespace kernel::devtree {
constinit SpinLock lock;
constinit Catalog catalog;
constinit ipc::PollSource events;
constinit thread::WaitQueue changed;

namespace {
constinit OwnedArray<Entry> functions;

Entry* function(uint64_t record) {
    return record && record <= functions.size ? &functions[record - 1] : nullptr;
}

void basename(char (&out)[64], const char* path) {
    const char* name = path;
    for (; *path; ++path)
        if (*path == '/')
            name = path + 1;
    __builtin_memset(out, 0, sizeof(out));
    if (size_t(path - name) < sizeof(out))
        __builtin_memcpy(out, name, path - name);
}
}

void wake() {
    changed.wake_all();
    events.notify();
}

uint64_t add(Entry& entry, const tunix_device_record& record) {
    uint64_t id;
    {
        LockedIrq guard(lock);
        id = catalog.insert(entry, record);
    }
    if (id)
        wake();
    return id;
}

void change(Entry& entry, unsigned flags, unsigned action) {
    {
        LockedIrq guard(lock);
        if (!entry.record.id || entry.record.flags == flags)
            return;
        entry.record.flags = flags;
        catalog.notify(entry, action);
    }
    wake();
}

void remove(Entry& entry) {
    {
        LockedIrq guard(lock);
        if (!entry.record.id)
            return;
        catalog.remove(entry);
    }
    wake();
}

bool initialize() {
    const auto& inventory = pci::platform_inventory();
    if (!inventory.count)
        return true;
    if (!functions.allocate(inventory.count))
        return false;

    // Publish in two passes: firmware enumeration order need not put bridges
    // before children. No userspace reader exists until after this boot phase.
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto& f = inventory.functions[i];
        tunix_device_record value{};
        value.kind = TU_DEV_PCI;
        value.source = i + 1;
        value.flags = TU_DEV_F_READY | (f.diagnostic_only ? TU_DEV_F_DIAGNOSTIC : 0);
        value.segment = f.address.segment;
        value.bus = f.address.bus;
        value.slot = f.address.device;
        value.function = f.address.function;
        value.vendor = f.vendor;
        value.product = f.device_id;
        value.class_code = f.class_revision >> 8;
        value.pci_revision = uint8_t(f.class_revision);
        LockedIrq guard(lock);
        if (!catalog.insert(functions[i], value))
            return false;
    }
    for (size_t i = 0; i < inventory.count; ++i) {
        const auto parent = inventory.functions[i].parent;
        if (parent < inventory.count) {
            LockedIrq guard(lock);
            functions[i].record.parent = functions[parent].record.id;
        }
    }
    return true;
}

uint64_t pci_id(uint64_t record) {
    const auto* f = function(record);
    return f ? f->record.id : 0;
}

void candidate(uint64_t record, const char* path) {
    if (auto* f = function(record)) {
        LockedIrq guard(lock);
        basename(f->record.candidate, path);
        catalog.notify(*f, TU_DEV_CHANGE);
    }
    wake();
}

void bind(uint64_t record, const char* path) {
    if (auto* f = function(record)) {
        LockedIrq guard(lock);
        basename(f->record.driver, path);
        f->record.flags |= TU_DEV_F_BOUND;
        catalog.notify(*f, TU_DEV_BIND);
    }
    wake();
}

void unbind(uint64_t record, bool failed) {
    {
        LockedIrq guard(lock);
        auto* f = function(record);
        if (!f || (!failed && !(f->record.flags & TU_DEV_F_BOUND)))
            return;
        if (failed) {
            // Quarantine retains the old grant. Never report it as reusable.
            f->record.flags |= TU_DEV_F_FAULT;
            catalog.notify(*f, TU_DEV_FAULT);
        } else {
            f->record.flags &= ~TU_DEV_F_BOUND;
            __builtin_memset(f->record.driver, 0, sizeof(f->record.driver));
            catalog.notify(*f, TU_DEV_UNBIND);
        }
    }
    wake();
}

bool lookup(uint64_t id, tunix_device_record& record) {
    LockedIrq guard(lock);
    const auto* entry = catalog.find(id);
    if (!entry || (entry->record.flags & TU_DEV_F_REMOVING))
        return false;
    record = entry->record;
    return true;
}

void disk_added(DiskEntry& entry, const block::Device& disk) {
    const auto& meta = disk.metadata;
    tunix_device_record value{};
    value.kind = TU_DEV_DISK;
    value.source = uint64_t(disk.index) + 1;
    value.unit = disk.index;
    value.revision = 1;
    value.first = 0;
    value.sectors = disk.geometry.sectors;
    value.sector_bytes = disk.geometry.sector_bytes;
    value.flags = TU_DEV_F_READY | (disk.geometry.writable ? TU_DEV_F_WRITABLE : 0);
    value.transport = meta.transport == block::Transport::usb    ? TU_DISK_USB
                      : meta.transport == block::Transport::nvme ? TU_DISK_NVME
                      : meta.transport == block::Transport::ahci ? TU_DISK_AHCI
                                                                 : TU_DISK_UNKNOWN;
    value.parent = meta.usb_parent;
    if (!value.parent && meta.pci_valid) {
        const auto& inventory = pci::platform_inventory();
        const pci::Address address{meta.segment, meta.bus, meta.slot, meta.function};
        for (size_t i = 0; i < inventory.count; ++i)
            if (inventory.functions[i].address == address) {
                value.parent = pci_id(i + 1);
                break;
            }
    }
    add(entry, value);
}
}
