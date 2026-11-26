#pragma once
#include <kernel/block_device.hpp>
#include <kernel/partition.hpp>
#include <tunix/hardware_info.h>
#include <tunix/abi.h>

namespace kernel::block::observation {
// Copied descriptive state, externally serialized. A catalog is published only
// from a fully validated parser result while trusted views exclude whole-medium
// mutation. Each view withdraws its reference before returning that exclusion.
// Observational leases never authorize disk access.
class Registry {
public:
    uint64_t publish(unsigned disk, const Geometry& geometry, const partition::Catalog& table,
                     bool writable = true) {
        if (disk >= max_devices || table.count > partition::capacity)
            return 0;
        if (media_[disk].lease) {
            if (writable || (media_[disk].flags & TU_MEDIA_WRITE_OWNER) ||
                media_[disk].partitions != table.count)
                return 0;
            // Independent frozen readers share the same immutable epoch. Compare
            // all exposed fields before sharing an existing publication.
            for (unsigned i = 0; i < table.count; ++i) {
                const auto& a = entries_[disk][i];
                const auto& b = table.entries[i];
                if (a.number != b.number || a.first != b.first || a.sectors != b.sectors ||
                    a.sector_bytes != geometry.sector_bytes ||
                    a.format !=
                        (table.format == partition::Format::mbr ? TU_PART_MBR : TU_PART_GPT))
                    return 0;
            }
            return retain(media_[disk].lease) ? media_[disk].lease : 0;
        }
        if (next_id_ > UINT64_MAX - table.count - 1 || !advance())
            return 0;
        const auto lease = ++next_id_;
        media_[disk] = {disk + 1, lease, table.count,
                        uint32_t(TU_MEDIA_CATALOG_KNOWN | (writable ? TU_MEDIA_WRITE_OWNER : 0))};
        references_[disk] = 1;
        for (unsigned i = 0; i < table.count; ++i) {
            const auto& e = table.entries[i];
            entries_[disk][i] = {++next_id_,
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
        for (unsigned disk = 0; disk < max_devices; ++disk)
            if (lease && media_[disk].lease == lease &&
                !(media_[disk].flags & TU_MEDIA_WRITE_OWNER)) {
                if (references_[disk] == UINT32_MAX)
                    return false;
                ++references_[disk];
                return true;
            }
        return false;
    }

    bool withdraw(uint64_t lease) {
        for (unsigned disk = 0; disk < max_devices; ++disk)
            if (lease && media_[disk].lease == lease) {
                if (--references_[disk])
                    return true;
                (void)advance(); // Still clear claims when generation space is exhausted.
                media_[disk] = {};
                return true;
            }
        return false;
    }

    uint64_t select(uint64_t lease, const partition::Entry& selected) {
        for (unsigned disk = 0; disk < max_devices; ++disk)
            if (lease && media_[disk].lease == lease) {
                for (unsigned i = 0; i < media_[disk].partitions; ++i) {
                    auto& e = entries_[disk][i];
                    if (e.number == selected.number && e.first == selected.first &&
                        e.sectors == selected.sectors) {
                        if (!advance())
                            return 0;
                        e.flags |= TU_PART_SELECTED;
                        return e.identity;
                    }
                }
            }
        return 0;
    }

    bool unselect(uint64_t id) {
        auto* entry = find(id);
        if (!entry || !advance()) return false;
        entry->flags = entry->filesystem = 0;
        entry->mount_device = 0;
        return true;
    }

    bool filesystem(uint64_t id, unsigned type, uint64_t device) {
        auto* entry = find(id);
        if (!entry || !(entry->flags & TU_PART_SELECTED) || !advance())
            return false;
        entry->filesystem = type;
        entry->mount_device = device;
        return true;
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
        for (unsigned disk = 0; disk < max_devices; ++disk)
            if (lease && media_[disk].lease == lease) {
                if (!advance())
                    return;
                media_[disk].flags |= TU_MEDIA_FAILED;
                for (unsigned i = 0; i < media_[disk].partitions; ++i)
                    entries_[disk][i].flags |= TU_PART_FAILED;
            }
    }

    void disconnect(unsigned disk) {
        if (disk < max_devices && !offline_[disk]) {
            (void)advance();
            offline_[disk] = true;
        }
    }

    long query(struct tunix_hardware_query& out, unsigned devices) const {
        // Each append advances the snapshot even before its first catalog scan.
        if (exhausted_ || generation_ > UINT64_MAX - devices)
            return -TU_EOVERFLOW;
        const bool media = out.kind == TU_HARDWARE_BLOCK_MEDIA;
        const uint64_t limit = media ? devices : uint64_t(devices) * partition::capacity;
        if (devices > max_devices || out.cursor > limit || (!out.generation && out.cursor))
            return -TU_EINVAL;
        const auto generation = generation_ + devices;
        if (out.generation && out.generation != generation)
            return -TU_EAGAIN;
        const auto cursor = out.cursor;
        const auto kind = out.kind;
        out = {};
        out.version = TU_HARDWARE_VERSION;
        out.bytes = sizeof(out);
        out.kind = kind;
        out.cursor = cursor;
        out.generation = generation;
        out.status = exhausted_ ? TU_HARDWARE_PARTIAL : TU_HARDWARE_COMPLETE;
        for (unsigned i = 0; i < devices; ++i)
            out.total += media ? 1 : media_[i].partitions;
        while (out.cursor < limit && out.count < TU_HARDWARE_BATCH) {
            const auto index = out.cursor++;
            if (media) {
                auto& record = out.records.media[out.count++];
                record = media_[index];
                record.identity = index + 1;
                if (offline_[index])
                    record.flags |= TU_MEDIA_OFFLINE;
            } else {
                const unsigned disk = index / partition::capacity,
                               part = index % partition::capacity;
                if (part < media_[disk].partitions)
                    out.records.partitions[out.count++] = entries_[disk][part];
            }
        }
        return 0;
    }

private:
    tunix_partition_record* find(uint64_t id) {
        if (!id)
            return nullptr;
        for (unsigned disk = 0; disk < max_devices; ++disk)
            for (unsigned i = 0; i < media_[disk].partitions; ++i)
                if (entries_[disk][i].identity == id)
                    return &entries_[disk][i];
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

    bool offline_[max_devices]{};
    unsigned references_[max_devices]{};
    tunix_block_media media_[max_devices]{};
    tunix_partition_record entries_[max_devices][partition::capacity]{};
    uint64_t generation_ = 1, next_id_ = 0;
    bool exhausted_ = false;
};

uint64_t publish(const Device&, const partition::Catalog&, bool writable = true);
bool retain(uint64_t lease);
void withdraw(uint64_t lease);
uint64_t select(uint64_t lease, const partition::Entry&);
void filesystem(uint64_t id, unsigned type, uint64_t mount_device);
void unselect(uint64_t id);
void mounted(uint64_t id, bool attached, bool root = false);
void failed(uint64_t lease);
void disconnect(const Device&);
long query(struct tunix_hardware_query&);
}
