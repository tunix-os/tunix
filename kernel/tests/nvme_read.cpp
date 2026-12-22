// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/nvme.hpp>
#include <kernel/partition_view.hpp>
#include <kernel/fat32.hpp>
#include <kernel/ext2.hpp>
#include <kernel/heap.hpp>
#include <kernel/console.hpp>
#include <kernel/debug.hpp>
#include <new>

namespace kernel::nvme {
/** Read-only physical qualification; never mounts, repairs or writes media. */
void read_test() {
#if TUNIX_NVME_READ_TEST
    struct Scratch {
        partition::Workspace work;
        partition::Catalog catalog;
        ext2::Workspace ext;
        uint8_t bytes[4096];
    };

    auto* allocation = memory::allocate(sizeof(Scratch), alignof(Scratch));
    if (!allocation)
        debug::panic("nvme-read", "scratch allocation failed");
    auto* scratch = new (allocation) Scratch{};
    unsigned disks = 0, fat_volumes = 0, ext2_volumes = 0, ext4_volumes = 0;
    for (size_t n = 0; n < block::device_count(); ++n) {
        const auto& disk = *block::device(n);
        if (disk.metadata.transport != block::Transport::nvme)
            continue;
        partition::ReadOnlyView whole;
        if (whole.open_disk(disk) ||
            whole.discover(scratch->work, scratch->catalog) != partition::Error::none)
            debug::panic("nvme-read", "read-only partition discovery failed");
        ++disks;
        console::printf("nvme-read: namespace=%u partitions=%u format=%u readonly=%u\n",
                        uint64_t(disk.metadata.unit), uint64_t(scratch->catalog.count),
                        uint64_t(scratch->catalog.format), uint64_t(!disk.geometry.writable));
        for (unsigned p = 0; p < scratch->catalog.count; ++p) {
            const auto& entry = scratch->catalog.entries[p];
            partition::ReadOnlyView slice;
            if (whole.slice(entry, slice) || slice.read(0, scratch->bytes, 4096))
                debug::panic("nvme-read", "partition read failed");
            fat32::Volume fat;
            ext2::Volume ext;
            const auto format = ext2::format_hint(ext2::htree::u32(scratch->bytes + 1024 + 96));
            if (!fat.open(slice.reader())) {
                fat32::Volume::Cursor cursor;
                fat32::Entry item;
                if (fat.begin(fat.root(), cursor))
                    debug::panic("nvme-read", "FAT32 root failed");
                console::printf("nvme-read: partition=%u FAT32 root verified\n",
                                uint64_t(entry.number));
                for (unsigned i = 0; i < 8; ++i) {
                    const auto result = fat.next(cursor, item);
                    if (result < 0)
                        debug::panic("nvme-read", "FAT32 directory failed");
                    if (!result)
                        break;
                    console::printf("nvme-read: FAT32 entry=%s\n", item.name);
                }
                ++fat_volumes;
            } else if (!ext.open(slice.reader(), scratch->ext, false, format)) {
                const char* name = ext2::format_name(format);
                ext2::Inode root;
                ext2::Entry item;
                uint64_t cursor = 0;
                if (ext.inode(2, root))
                    debug::panic("nvme-read", "ext root failed");
                console::printf("nvme-read: partition=%u %s root verified\n",
                                uint64_t(entry.number), name);
                for (unsigned i = 0; i < 8; ++i) {
                    const auto result = ext.next(root, cursor, item);
                    if (result < 0)
                        debug::panic("nvme-read", "ext directory failed");
                    if (!result)
                        break;
                    console::printf("nvme-read: %s entry=%s\n", name, item.name);
                }
                if (format == ext2::Format::ext4)
                    ++ext4_volumes;
                else
                    ++ext2_volumes;
            } else {
                console::printf("nvme-read: partition=%u filesystem unsupported; left untouched\n",
                                uint64_t(entry.number));
            }
        }
    }
    console::printf("nvme-read: complete disks=%u FAT32=%u ext2=%u ext4=%u interrupts=%u\n",
                    uint64_t(disks), uint64_t(fat_volumes), uint64_t(ext2_volumes),
                    uint64_t(ext4_volumes), interrupt_count());
    scratch->~Scratch();
    memory::deallocate(allocation);
#endif
}
}
