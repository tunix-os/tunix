#include <kernel/ext2_vfs.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <new>

namespace kernel::vfs {
void disk_root_boot() {
#if TUNIX_ROOT_DISK
    static_assert(!TUNIX_ROOT_NVME || TUNIX_ROOT_UNIT > 0);
    static_assert(TUNIX_ROOT_UNIT >= 0 && TUNIX_ROOT_UNIT < UINT32_MAX);
    static_assert(TUNIX_ROOT_PARTITION > 0 && TUNIX_ROOT_PARTITION <= 128);
    static_assert(TUNIX_ROOT_SEGMENT >= 0 && TUNIX_ROOT_SEGMENT <= 65535);
    static_assert(TUNIX_ROOT_BUS >= -1 && TUNIX_ROOT_BUS <= 255);
    static_assert(TUNIX_ROOT_SLOT >= 0 && TUNIX_ROOT_SLOT < 32);
    static_assert(TUNIX_ROOT_FUNCTION >= 0 && TUNIX_ROOT_FUNCTION < 8);
    const block::Selector selector{
        TUNIX_ROOT_NVME ? block::Transport::nvme : block::Transport::ahci,
        TUNIX_ROOT_UNIT, TUNIX_ROOT_BUS >= 0, TUNIX_ROOT_SEGMENT,
        uint8_t(TUNIX_ROOT_BUS), TUNIX_ROOT_SLOT, TUNIX_ROOT_FUNCTION};
    auto* device = block::select(selector);
    auto* storage = memory::allocate(sizeof(ext2::Filesystem), alignof(ext2::Filesystem));
    if (!device || !storage) {
        memory::deallocate(storage);
        KLOG(error, "root", "disk selection unavailable or ambiguous; using embedded recovery");
        return;
    }
    auto* filesystem = new (storage) ext2::Filesystem;
    // Selection never grants hardware ownership. Only a previously admitted
    // controller's exact transport/unit (and optional PCI location) can match.
    auto error = filesystem->open_writable(*device, TUNIX_ROOT_PARTITION, false);
    const char* operation = error ? "mount" : "namespace publication";
    if (!error)
        error = publish_boot_root(filesystem->root());
    if (error) {
        (void)filesystem->close();
        filesystem->~Filesystem();
        memory::deallocate(filesystem);
        KLOG(error, "root", "disk refused error=-%u during %s; using embedded recovery",
             uint64_t(-error), operation);
        KLOG(warning, "root", "check the data image offline; dirty ext2 requires explicit repair");
        return;
    }
    KLOG(info, "root",
         "ext2 root active; devfs=/dev embedded=/recovery init=authenticated-embedded");
#endif
}
}
