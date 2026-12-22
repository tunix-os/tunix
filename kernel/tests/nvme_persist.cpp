// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/nvme.hpp>
#include <kernel/nvme_write_window.hpp>
#include <kernel/ext2_vfs.hpp>
#include <kernel/ext2.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <new>

namespace kernel::nvme {
void persistence_boot() {
#if TUNIX_NVME_PERSIST_TEST
    // This explicit profile mounts only the independently selected identity.
    // It never formats media or creates files automatically. The USB shell
    // performs bounded file operations through the normal VFS/power paths.
    struct Scratch {
        partition::Workspace work;
        partition::Catalog catalog;
        ext2::Workspace ext;
        uint8_t super[1024];
    };

    auto require = [](bool okay, const char* stage) {
        if (!okay) {
            KLOG(error, "nvme-persist", "admission refused stage=%s", stage);
            debug::panic("nvme-persist", "identity, mount or write-window refused");
        }
    };
    const auto* disk = block::select({block::Transport::nvme, 1});
    auto* allocation = memory::allocate(sizeof(Scratch), alignof(Scratch));
    require(disk && allocation, "device/allocation");
    auto* scratch = new (allocation) Scratch{};
    partition::ReadOnlyView whole, slice;
    require(!whole.open_disk(*disk), "disk reader");
    require(whole.discover(scratch->work, scratch->catalog) == partition::Error::none,
            "GPT discovery");
    require(scratch->catalog.format == partition::Format::gpt, "GPT format");
    const partition::Entry* selected = nullptr;
    for (unsigned i = 0; i < scratch->catalog.count; ++i) {
        const auto& entry = scratch->catalog.entries[i];
        if (identity_matches(entry.unique_guid, TUNIX_NVME_PERSIST_PARTUUID)) {
            require(!selected, "duplicate partition UUID");
            selected = &entry;
        }
    }
    require(selected && !selected->attributes, "partition UUID/attributes");
    require(!whole.slice(*selected, slice), "partition slice");
    require(!slice.read(1024, scratch->super, sizeof(scratch->super)), "superblock read");
    require(identity_matches(scratch->super + 104, TUNIX_NVME_PERSIST_FSUUID), "filesystem UUID");
    const char label[] = "TUNIX";
    for (unsigned i = 0; i < 16; ++i)
        require(scratch->super[120 + i] == (i < sizeof(label) ? uint8_t(label[i]) : 0),
                "filesystem label");
    ext2::Volume volume;
    const auto format = ext2::format_hint(ext2::htree::u32(scratch->super + 96));
    const auto* name = ext2::format_name(format);
    const auto opened = volume.open(slice.reader(), scratch->ext, TUNIX_ROOT_DISK, format);
    // An installed root has a private recovery preview and signed boot
    // checker. Only that profile may continue past a dirty ext4 journal.
    // The standalone /mnt probe has no recovery phase and stays clean-only.
    const bool preview =
        TUNIX_ROOT_DISK && format == ext2::Format::ext4 && opened == -TU_ENOTRECOVERABLE;
    if (opened && !preview)
        KLOG(error, "nvme-persist", "%s admission error=%u state=%x", name, uint64_t(-opened),
             uint64_t(ext2::htree::u16(scratch->super + 58)));
    require(!opened || preview, "filesystem layout");
    const auto entry = *selected;
#if TUNIX_ROOT_DISK
    // The ordinary disk-root owner mounts after this identity gate. Require its
    // selector to name precisely the device and partition just authorized.
    require(TUNIX_ROOT_NVME && TUNIX_ROOT_UNIT == disk->metadata.unit &&
                TUNIX_ROOT_PARTITION == entry.number &&
                (TUNIX_ROOT_BUS < 0 || (disk->metadata.segment == TUNIX_ROOT_SEGMENT &&
                                        disk->metadata.bus == uint8_t(TUNIX_ROOT_BUS) &&
                                        disk->metadata.slot == TUNIX_ROOT_SLOT &&
                                        disk->metadata.function == TUNIX_ROOT_FUNCTION)),
            "root selector");
#endif
    // Retire frozen-reader leases before admitting the single filesystem writer.
    slice.reset();
    whole.reset();
    require(allow_partition_writes(*disk, entry.first, entry.sectors), "write window");
#if TUNIX_ROOT_DISK
    KLOG(info, "nvme-persist",
         "verified root partition=%u; bounded writes enabled fs=%s preview=%u",
         uint64_t(entry.number), name, uint64_t(preview));
#else
    auto* backing = memory::allocate(sizeof(ext2::Filesystem), alignof(ext2::Filesystem));
    require(backing, "mount allocation");
    auto* fs = new (backing) ext2::Filesystem;
    vfs::Path covered;
    require(!vfs::resolve(vfs::root(), "/mnt", covered), "mountpoint");
    require(!fs->open_writable(*disk, entry.number, true, format) && !fs->attach(covered),
            "writable mount");
    KLOG(info, "nvme-persist",
         "verified %s at /mnt partition=%u first=%u sectors=%u; bounded writes enabled", name,
         uint64_t(entry.number), entry.first, entry.sectors);
#endif
    scratch->~Scratch();
    memory::deallocate(allocation);
#endif
}
}
