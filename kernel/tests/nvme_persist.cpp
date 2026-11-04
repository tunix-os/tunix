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

    auto require = [](bool okay) {
        if (!okay)
            debug::panic("nvme-persist", "identity, mount or write-window refused");
    };
    const auto* disk = block::select({block::Transport::nvme, 1});
    auto* allocation = memory::allocate(sizeof(Scratch), alignof(Scratch));
    require(disk && allocation);
    auto* scratch = new (allocation) Scratch{};
    partition::ReadOnlyView whole, slice;
    require(!whole.open_disk(*disk) &&
            whole.discover(scratch->work, scratch->catalog) == partition::Error::none &&
            scratch->catalog.format == partition::Format::gpt);
    const partition::Entry* selected = nullptr;
    for (unsigned i = 0; i < scratch->catalog.count; ++i) {
        const auto& entry = scratch->catalog.entries[i];
        if (identity_matches(entry.unique_guid, TUNIX_NVME_PERSIST_PARTUUID)) {
            require(!selected);
            selected = &entry;
        }
    }
    require(selected && !selected->attributes && !whole.slice(*selected, slice) &&
            !slice.read(1024, scratch->super, sizeof(scratch->super)));
    require(identity_matches(scratch->super + 104, TUNIX_NVME_PERSIST_FSUUID));
    const char label[] = "TUNIX";
    for (unsigned i = 0; i < 16; ++i)
        require(scratch->super[120 + i] == (i < sizeof(label) ? uint8_t(label[i]) : 0));
    ext2::Volume volume;
    require(!volume.open(slice.reader(), scratch->ext));
    const auto entry = *selected;
    // Retire frozen-reader leases before admitting the single filesystem writer.
    slice.reset();
    whole.reset();
    require(allow_partition_writes(*disk, entry.first, entry.sectors));
    auto* backing = memory::allocate(sizeof(ext2::Filesystem), alignof(ext2::Filesystem));
    require(backing);
    auto* fs = new (backing) ext2::Filesystem;
    vfs::Path covered;
    require(!vfs::resolve(vfs::root(), "/mnt", covered));
    require(!fs->open_writable(*disk, entry.number, true) && !fs->attach(covered));
    KLOG(info, "nvme-persist",
         "verified ext2 at /mnt partition=%u first=%u sectors=%u; bounded writes enabled",
         uint64_t(entry.number), entry.first, entry.sectors);
    scratch->~Scratch();
    memory::deallocate(allocation);
#endif
}
}
