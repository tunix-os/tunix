// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "tree_internal.hpp"
#include <kernel/partition_media.hpp>
#include <kernel/storage_control.hpp>
#include <kernel/task_resources.hpp>
#include <kernel/volume_selector.hpp>

namespace kernel::devtree {
unsigned changes;

/// Keep partition slots in the parser's on-disk order, including gaps in the
/// numbering. Only the records on the pending list need their labels probed.
/// A raw partition writer can thus retire one identity without disturbing
/// mounted siblings or allocating anything in the invalidation path.
struct VolumeSet {
    struct Slot : Entry {
        unsigned number = 0; ///< Immutable even when the catalog clears the record.
        size_t next = 0;
    };

    task_resource::Ticket charge;
    OwnedArray<Slot> entries;
    size_t pending = 0;   ///< Index or entries.size if completely published.
    size_t remaining = 0; ///< Slots left during full retirement under the catalog lock.

    Slot* find(unsigned number) {
        size_t lo = 0, hi = entries.size;
        while (lo < hi) {
            const auto mid = lo + (hi - lo) / 2;
            if (entries[mid].number < number)
                lo = mid + 1;
            else
                hi = mid;
        }
        if (lo == entries.size || entries[lo].number != number || !entries[lo].record.id)
            return nullptr;
        return &entries[lo];
    }

    void withdraw(unsigned number) {
        if (auto* slot = find(number)) {
            catalog.remove(*slot);
            slot->next = pending;
            pending = slot - entries.data;
        }
    }
};

namespace {
struct Probe {
    VolumeSet* fresh = nullptr;
    DiskEntry* entry = nullptr;
    size_t count = 0, next = 0;
    tunix_device_record disk;
};

long identify(void* context, const partition::Reader& reader, const partition::Catalog& table) {
    auto& probe = *static_cast<Probe*>(context);
    if (!probe.fresh && probe.count != table.count)
        return -TU_EIO;
    if (!table.count)
        return 0;
    if (auto* set = probe.fresh) {
        using namespace task_resource;
        if (reserve(set->charge, Kind::metadata, Origin::user,
                    sizeof(*set) + sizeof(VolumeSet::Slot) * table.count) !=
                task_resource::Error::none ||
            !set->entries.allocate(table.count))
            return -TU_ENOMEM;
        set->charge.commit();
        set->remaining = table.count;
    }

    for (auto i = probe.next; i < table.count;) {
        const auto& part = table.entries[i];
        partition::Extent range{};
        if (partition::extent(reader, part, range) != partition::Error::none)
            return -TU_EIO;
        auto value = probe.disk;
        value.kind = TU_DEV_PARTITION;
        value.id = value.sequence = 0;
        value.parent = probe.disk.id;
        value.unit = part.number;
        value.first = part.first;
        value.sectors = part.sectors;
        value.flags &= TU_DEV_F_WRITABLE;
        value.flags |= TU_DEV_F_READY;
        storage::Labels labels{};
        storage::partition_id(table, part, value.partuuid);
        // A bad filesystem superblock need not hide a valid partition.
        if (storage::filesystem_id(reader, range, labels))
            value.flags |= TU_DEV_F_FAULT;
        else {
            value.filesystem = labels.filesystem;
            __builtin_memcpy(value.uuid, labels.uuid, sizeof(value.uuid));
        }

        if (probe.fresh) {
            auto& slot = probe.fresh->entries[i];
            slot.record = value;
            slot.number = part.number;
            slot.next = ++i;
        } else {
            // Never retain a pointer into the disk-owned set across I/O.
            // Unplug can free it without waiting on the same USB worker.
            LockedIrq guard(lock);
            if (probe.entry->record.sequence != probe.disk.sequence)
                return -TU_ESTALE;
            auto& slot = probe.entry->volumes->entries[i];
            if (slot.number != part.number || slot.record.id)
                return -TU_EIO;
            slot.record = value;
            i = slot.next;
        }
    }
    return 0;
}

void destroy(VolumeSet* set) {
    if (set) {
        set->~VolumeSet();
        memory::deallocate(set);
    }
}

enum class Reason { unplug, layout, open, close };

void invalidate(const block::Device& disk, Reason reason, unsigned partition = 0) {
    auto* entry = disk_entry(disk.index);
    if (!entry)
        return;
    const auto revision = storage::revision(disk);
    const bool retire_all = reason == Reason::unplug || reason == Reason::layout ||
                            (reason == Reason::open && !partition);
    {
        LockedIrq guard(lock);
        auto& record = entry->record;
        if (!record.id || (record.flags & TU_DEV_F_REMOVING))
            return;
        if (reason == Reason::open)
            ++entry->writers;
        if (reason == Reason::close && (!entry->writers || --entry->writers))
            return;
        if (retire_all)
            ++changes;
        record.flags &= ~(TU_DEV_F_SCANNED | TU_DEV_F_FAULT | TU_DEV_F_BUSY);
        if (entry->writers)
            record.flags |= TU_DEV_F_BUSY;
        if (reason == Reason::unplug) {
            record.flags = TU_DEV_F_REMOVING;
            catalog.notify(*entry, TU_DEV_REMOVING);
        } else {
            record.revision = revision;
            catalog.notify(*entry, TU_DEV_MEDIA);
            if (partition && entry->volumes)
                entry->volumes->withdraw(partition);
        }
    }

    if (!retire_all) {
        wake();
        return;
    }
    VolumeSet* retired;
    for (;;) {
        LockedIrq guard(lock);
        retired = entry->volumes;
        if (retired && retired->remaining) {
            catalog.remove(retired->entries[--retired->remaining]);
            continue;
        }
        entry->volumes = nullptr;
        if (reason == Reason::unplug)
            catalog.remove(*entry);
        --changes;
        break;
    }
    destroy(retired);
    wake();
}
}

void disk_removed(const block::Device& disk) {
    invalidate(disk, Reason::unplug);
}

void mount_changed(const block::Device& disk, unsigned number) {
    auto* entry = disk_entry(disk.index);
    if (!entry)
        return;
    {
        LockedIrq guard(lock);
        auto* slot = entry->volumes ? entry->volumes->find(number) : nullptr;
        if (!slot || (entry->record.flags & TU_DEV_F_REMOVING))
            return;
        // No mount path, login or namespace information crosses this boundary.
        catalog.notify(*slot, TU_DEV_CHANGE);
    }
    wake();
}

void media_changed(const block::Device& disk) {
    invalidate(disk, Reason::layout);
}

void raw_writer(const block::Device& disk, bool opening, unsigned partition) {
    invalidate(disk, opening ? Reason::open : Reason::close, opening ? partition : 0);
}

long scan(uint64_t id) {
    Probe probe{};
    {
        LockedIrq guard(lock);
        auto* item = catalog.find(id);
        if (!item || item->record.kind != TU_DEV_DISK)
            return -TU_ENODEV;
        probe.disk = item->record;
        if (changes || (probe.disk.flags & (TU_DEV_F_REMOVING | TU_DEV_F_BUSY)))
            return -TU_EAGAIN;
        if (probe.disk.flags & TU_DEV_F_SCANNED)
            return 0;
    }
    auto& entry = *disk_entry(probe.disk.unit);
    auto& disk = *block::device(probe.disk.unit);
    storage::Administration serialization(disk);
    if (!serialization.held)
        return -TU_EINTR;
    {
        LockedIrq guard(lock);
        if (entry.record.sequence != probe.disk.sequence)
            return -TU_ESTALE;
        if (entry.volumes) {
            probe.entry = &entry;
            probe.count = entry.volumes->entries.size;
            probe.next = entry.volumes->pending;
        }
    }
    if (!probe.entry) {
        auto* storage = memory::allocate(sizeof(VolumeSet), alignof(VolumeSet));
        if (!storage)
            return -TU_ENOMEM;
        probe.fresh = new (storage) VolumeSet{};
    }
    partition::Error reason;
    auto error = partition::inspect(disk, identify, &probe, &reason);
    // A blank disk is a successful empty inventory. Do not turn damaged
    // metadata or a short read into one. The kernel never retries an I/O
    // failure in a loop, and a transient allocation failure remains retryable.
    switch (reason) {
    case partition::Error::absent:
        error = probe.entry ? -TU_EIO : 0;
        break;
    case partition::Error::io:
        error = -TU_EIO;
        break;
    case partition::Error::no_memory:
        error = -TU_ENOMEM;
        break;
    case partition::Error::unsupported:
        error = -TU_ENOTSUP;
        break;
    default:
        break;
    }

    // Do not wait for the controller holding up this scan on unplug. Each
    // step accesses the disk-owned array only inside the catalog lock. The
    // last child and the SCANNED transition share a snapshot boundary.
    bool publishing = false, notified = false;
    for (;;) {
        LockedIrq guard(lock);
        if (entry.record.sequence != probe.disk.sequence) {
            error = -TU_ESTALE;
        } else if (error != -TU_EINTR && error != -TU_EAGAIN && error != -TU_ENOMEM) {
            if (probe.fresh && !error && probe.fresh->entries.size) {
                entry.volumes = probe.fresh;
                probe.fresh = nullptr;
            }
            if (!publishing && !error && entry.volumes) {
                publishing = true;
                ++changes;
            }
            if (publishing) {
                auto& set = *entry.volumes;
                if (set.pending < set.entries.size) {
                    auto& child = set.entries[set.pending];
                    if (catalog.insert(child, child.record)) {
                        set.pending = child.next;
                        continue;
                    }
                    error = -TU_EOVERFLOW;
                }
            }
            entry.record.flags |= TU_DEV_F_SCANNED;
            if (error)
                entry.record.flags |= TU_DEV_F_FAULT;
            catalog.notify(entry, error ? TU_DEV_FAULT : TU_DEV_MEDIA);
            notified = true;
        }
        if (publishing)
            --changes;
        break;
    }
    destroy(probe.fresh);
    if (notified)
        wake();
    return error;
}
}
