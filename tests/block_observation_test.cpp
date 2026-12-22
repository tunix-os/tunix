// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/block_observation.hpp>
#include <cassert>

using namespace kernel;

int main() {
    // Large bounded registries are static, just as in the kernel.
    static block::observation::Registry registry;
    partition::Catalog table{};
    table.format = partition::Format::mbr;
    assert(table.entries.ensure(257));
    table.count = 2;
    table.entries[0] = {2048, 4096, 0, 1, 0x83, {}, {}};
    table.entries[1] = {8192, 4096, 0, 3, 0x0c, {}, {}};
    block::Geometry geometry{32768, 512, 128, true, true};
    auto publish = [&](unsigned disk, const block::Geometry& g, const partition::Catalog& catalog,
                       bool write = true) {
        OwnedArray<tunix_partition_record> prepared;
        assert(prepared.ensure(catalog.count) && registry.prepare(disk));
        return registry.publish(disk, g, catalog, prepared, write);
    };
    auto withdraw = [&](uint64_t lease) {
        OwnedArray<tunix_partition_record> retired;
        return registry.withdraw(lease, retired);
    };
    struct tunix_hardware_query q{};
    q.kind = TU_HARDWARE_BLOCK_MEDIA;
    assert(!registry.query(q, 2) && q.count == 2 && !q.records.media[0].flags);
    const auto lease = publish(0, geometry, table);
    assert(lease && !publish(0, geometry, table));
    assert(registry.query(q, 2) == -TU_EAGAIN);
    q = {};
    q.kind = TU_HARDWARE_PARTITION;
    assert(!registry.query(q, 2) && q.total == 2 && q.count == 2);
    const auto first = q.records.partitions[0].identity;
    assert(q.records.partitions[1].number == 3 && q.records.partitions[1].lease == lease);
    auto forged = table.entries[0];
    ++forged.first;
    assert(!registry.select(lease, forged));
    assert(registry.select(lease, table.entries[0]) == first);
    assert(!registry.mounted(first, true, true)); // No filesystem association yet.
    const auto source = registry.filesystem(first, TU_FS_EXT2, 0x20000);
    assert(source.observation == first && source.disk == 0 && source.number == 1);
    assert(registry.mounted(first, true, true));
    q = {};
    q.kind = TU_HARDWARE_PARTITION;
    assert(!registry.query(q, 2));
    assert(q.records.partitions[0].flags ==
           (TU_PART_SELECTED | TU_PART_MOUNTED | TU_PART_BOOT_ROOT));
    registry.failed(lease);
    assert(registry.query(q, 2) == -TU_EAGAIN);
    assert(registry.mounted(first, false, false));
    q = {};
    q.kind = TU_HARDWARE_PARTITION;
    assert(!registry.query(q, 2) &&
           q.records.partitions[0].flags == (TU_PART_SELECTED | TU_PART_FAILED));
    assert(withdraw(lease) && !withdraw(lease));
    assert(!registry.mounted(first, true, false));
    assert(!registry.filesystem(first, TU_FS_EXT4, 0x30000).observation);
    q = {};
    q.kind = TU_HARDWARE_BLOCK_MEDIA;
    assert(!registry.query(q, 2) && !q.records.media[0].flags);
    const auto next = publish(0, geometry, table);
    assert(next > lease && !registry.select(lease, table.entries[0]));
    assert(registry.select(next, table.entries[0]) > first);
    q = {};
    q.kind = TU_HARDWARE_PARTITION;
    q.cursor = 2 * 257 + 1;
    assert(registry.query(q, 2) == -TU_EINVAL);
    // A full bounded table exercises continuation beyond the first batch.
    assert(withdraw(next));
    table.count = 257;
    for (unsigned i = 0; i < table.count; ++i)
        table.entries[i] = {2048 + i * 16, 8, 0, i + 1, 0x83, {}, {}};
    assert(publish(1, geometry, table));
    q = {};
    q.kind = TU_HARDWARE_PARTITION;
    unsigned seen = 0;
    do {
        assert(!registry.query(q, 2));
        seen += q.count;
    } while (q.count);
    assert(seen == 257 && q.total == seen);
    table.count = 2;
    const auto shared = publish(0, geometry, table, false);
    assert(shared && !publish(0, geometry, table));
    q = {};
    q.kind = TU_HARDWARE_BLOCK_MEDIA;
    assert(!registry.query(q, 2) && !(q.records.media[0].flags & TU_MEDIA_WRITE_OWNER));
    const auto stable_generation = q.generation;
    assert(publish(0, geometry, table, false) == shared);
    assert(registry.retain(shared)); // Slice retains the same frozen epoch.
    ++table.entries[0].first;
    assert(!publish(0, geometry, table, false));
    --table.entries[0].first;
    assert(withdraw(shared) && withdraw(shared));
    q.cursor = 0;
    assert(!registry.query(q, 2) && q.generation == stable_generation &&
           q.records.media[0].lease == shared);
    assert(withdraw(shared) && !registry.retain(shared));
    assert(registry.query(q, 2) == -TU_EAGAIN);
    q = {};
    q.kind = TU_HARDWARE_BLOCK_MEDIA;
    assert(!registry.query(q, 2) && !q.records.media[0].flags);
}
