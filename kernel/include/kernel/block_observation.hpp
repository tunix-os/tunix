// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/mounted_partition.hpp>
#include <kernel/block_device.hpp>
#include <kernel/partition.hpp>
#include <kernel/stable_index.hpp>
#include <tunix/hardware_info.h>
#include <tunix/abi.h>

namespace kernel::block::observation {
// Copied descriptive state, externally serialized. A catalog is published only
// from a fully validated parser result while trusted views exclude whole-medium
// mutation. Each view withdraws its reference before returning that exclusion.
// Observational leases never authorize disk access.
class Registry {
    struct Disk {
        tunix_block_media media{};
        OwnedArray<tunix_partition_record> entries;
        unsigned references = 0;
        bool offline = false;
    };

public:
    // Prepare backing before the caller takes the IRQ lock. The address stays
    // stable across publication of other disks.
    bool prepare(unsigned disk) {
        return disks_.prepare(disk);
    }

    uint64_t publish(unsigned disk, const Geometry& geometry, const partition::Catalog& table,
                     OwnedArray<tunix_partition_record>& prepared, bool writable = true) {
        auto* item = disks_.find(disk);
        if (!item || table.count > table.entries.size || table.count > prepared.size)
            return 0;
        if (disk >= span_)
            span_ = size_t(disk) + 1;
        if (item->media.lease) {
            if (writable || (item->media.flags & TU_MEDIA_WRITE_OWNER) ||
                item->media.partitions != table.count)
                return 0;
            // Independent frozen readers share the same immutable epoch. Compare
            // all exposed fields before sharing an existing publication.
            for (unsigned i = 0; i < table.count; ++i) {
                const auto& a = item->entries[i];
                const auto& b = table.entries[i];
                if (a.number != b.number || a.first != b.first || a.sectors != b.sectors ||
                    a.sector_bytes != geometry.sector_bytes ||
                    a.format !=
                        (table.format == partition::Format::mbr ? TU_PART_MBR : TU_PART_GPT))
                    return 0;
            }
            return retain(item->media.lease) ? item->media.lease : 0;
        }
        if (next_id_ > UINT64_MAX - table.count - 1 || !advance())
            return 0;
        item->entries = static_cast<OwnedArray<tunix_partition_record>&&>(prepared);
        const auto lease = ++next_id_;
        item->media = {disk + 1, lease, table.count,
                       uint32_t(TU_MEDIA_CATALOG_KNOWN | (writable ? TU_MEDIA_WRITE_OWNER : 0))};
        item->references = 1;
        for (unsigned i = 0; i < table.count; ++i) {
            const auto& e = table.entries[i];
            item->entries[i] = {++next_id_,
                                disk + 1,
                                e.first,
                                e.sectors,
                                lease,
                                e.number,
                                geometry.sector_bytes,
                                table.format == partition::Format::mbr ? TU_PART_MBR : TU_PART_GPT,
                                0,
                                TU_FS_UNKNOWN,
                                0,
                                0};
        }
        return lease;
    }

    bool retain(uint64_t lease) {
        auto* item = publication(lease);
        if (!item || (item->media.flags & TU_MEDIA_WRITE_OWNER) || item->references == UINT32_MAX)
            return false;
        ++item->references;
        return true;
    }

    bool withdraw(uint64_t lease, OwnedArray<tunix_partition_record>& retired) {
        auto* item = publication(lease);
        if (!item)
            return false;
        if (!--item->references) {
            (void)advance();
            retired = static_cast<OwnedArray<tunix_partition_record>&&>(item->entries);
            item->media = {};
        }
        return true;
    }

    uint64_t select(uint64_t lease, const partition::Entry& selected) {
        auto* item = publication(lease);
        if (!item)
            return 0;
        for (unsigned i = 0; i < item->media.partitions; ++i) {
            auto& entry = item->entries[i];
            if (entry.number == selected.number && entry.first == selected.first &&
                entry.sectors == selected.sectors && advance()) {
                entry.flags |= TU_PART_SELECTED;
                return entry.identity;
            }
        }
        return 0;
    }

    bool unselect(uint64_t id) {
        auto* entry = find(id);
        if (!entry || !advance())
            return false;
        entry->flags = entry->filesystem = 0;
        entry->mount_device = 0;
        return true;
    }

    MountedPartition filesystem(uint64_t id, unsigned type, uint64_t device) {
        auto* entry = find(id);
        if (!entry || !(entry->flags & TU_PART_SELECTED) || !advance())
            return {};
        entry->filesystem = type;
        entry->mount_device = device;
        return {id, uint32_t(entry->disk - 1), entry->number};
    }

    bool mounted(uint64_t id, bool attached, bool root) {
        auto* entry = find(id);
        if (!entry || !entry->mount_device || !advance())
            return false;
        entry->flags &= ~(TU_PART_MOUNTED | TU_PART_BOOT_ROOT);
        if (attached)
            entry->flags |= TU_PART_MOUNTED | (root ? TU_PART_BOOT_ROOT : 0);
        return true;
    }

    void failed(uint64_t lease) {
        auto* item = publication(lease);
        if (item && advance()) {
            item->media.flags |= TU_MEDIA_FAILED;
            for (unsigned i = 0; i < item->media.partitions; ++i)
                item->entries[i].flags |= TU_PART_FAILED;
        }
    }

    void disconnect(unsigned disk) {
        auto* item = disks_.find(disk);
        if (item && !item->offline) {
            (void)advance();
            item->offline = true;
        }
    }

    long query(struct tunix_hardware_query& out, unsigned devices) const {
        // Each append advances the snapshot even before its first catalog scan.
        if (exhausted_ || generation_ > UINT64_MAX - devices)
            return -TU_EOVERFLOW;
        const bool media = out.kind == TU_HARDWARE_BLOCK_MEDIA;
        if (!out.generation && out.cursor)
            return -TU_EINVAL;
        const auto generation = generation_ + devices;
        if (out.generation && out.generation != generation)
            return -TU_EAGAIN;
        uint64_t limit = media ? devices : 0;
        if (!media)
            for (unsigned i = 0; i < devices; ++i)
                if (const auto* item = disks_.find(i))
                    limit += item->media.partitions;
        if (limit > UINT32_MAX)
            return -TU_EOVERFLOW;
        if (out.cursor > limit)
            return -TU_EINVAL;
        const auto cursor = out.cursor;
        const auto kind = out.kind;
        out = {};
        out.version = TU_HARDWARE_VERSION;
        out.bytes = sizeof(out);
        out.kind = kind;
        out.cursor = cursor;
        out.generation = generation;
        out.status = exhausted_ ? TU_HARDWARE_PARTIAL : TU_HARDWARE_COMPLETE;
        out.total = limit;
        unsigned disk = 0;
        uint64_t first = 0;
        while (out.cursor < limit && out.count < TU_HARDWARE_BATCH) {
            const auto index = out.cursor++;
            if (media) {
                auto& record = out.records.media[out.count++];
                const auto* item = disks_.find(index);
                if (item)
                    record = item->media;
                record.identity = index + 1;
                if (item && item->offline)
                    record.flags |= TU_MEDIA_OFFLINE;
            } else {
                for (;;) {
                    const auto* item = disks_.find(disk);
                    const auto count = item ? item->media.partitions : 0;
                    if (index - first < count)
                        break;
                    first += count;
                    ++disk;
                }
                out.records.partitions[out.count++] = disks_.find(disk)->entries[index - first];
            }
        }
        return 0;
    }

private:
    Disk* publication(uint64_t lease) {
        if (lease)
            for (size_t i = 0; i < span_; ++i)
                if (auto* item = disks_.find(i); item && item->media.lease == lease)
                    return item;
        return nullptr;
    }

    tunix_partition_record* find(uint64_t id) {
        if (!id)
            return nullptr;
        for (size_t disk = 0; disk < span_; ++disk) {
            auto* item = disks_.find(disk);
            if (item && id > item->media.lease && id - item->media.lease <= item->media.partitions)
                return &item->entries[id - item->media.lease - 1];
        }
        return nullptr;
    }

    bool advance() {
        if (generation_ == UINT64_MAX) {
            exhausted_ = true;
            return false;
        }
        ++generation_;
        return true;
    }

    StableIndex<Disk> disks_;
    size_t span_ = 0;
    uint64_t generation_ = 1, next_id_ = 0;
    bool exhausted_ = false;
};

extern Registry registry; ///< Each disk enrolls before registry publication.
uint64_t publish(const Device&, const partition::Catalog&, bool writable = true);
bool retain(uint64_t lease);
void withdraw(uint64_t lease);
uint64_t select(uint64_t lease, const partition::Entry&);
MountedPartition filesystem(uint64_t id, unsigned type, uint64_t mount_device);
void unselect(uint64_t id);
void mounted(MountedPartition source, bool attached, bool root = false);
void failed(uint64_t lease);
void disconnect(const Device&);
long query(struct tunix_hardware_query&);
}
