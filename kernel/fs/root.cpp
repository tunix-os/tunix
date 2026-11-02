#include <kernel/ext2_vfs.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <new>

namespace kernel::vfs {
void disk_root_boot() {
#if TUNIX_ROOT_DISK
    auto* device = block::device(0);
    auto* storage = memory::allocate(sizeof(ext2::Filesystem), alignof(ext2::Filesystem));
    if (!device || !storage) {
        memory::deallocate(storage);
        KLOG(error, "root", "disk unavailable; using embedded recovery");
        return;
    }
    auto* filesystem = new (storage) ext2::Filesystem;
    // An explicit build/launch profile selects the first partition of the
    // reviewed additional AHCI disk. Never probe or take over the boot disk.
    auto error = filesystem->open_writable(*device, 1, false);
    if (!error)
        error = publish_boot_root(filesystem->root());
    if (error) {
        (void)filesystem->close();
        filesystem->~Filesystem();
        memory::deallocate(filesystem);
        KLOG(error, "root", "disk refused error=-%u; using embedded recovery", uint64_t(-error));
        KLOG(warning, "root", "check the data image offline; dirty ext2 requires explicit repair");
        return;
    }
    KLOG(info, "root",
         "ext2 root active; devfs=/dev embedded=/recovery init=authenticated-embedded");
#endif
}
}
