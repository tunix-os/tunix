#include <kernel/ext2_vfs.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <kernel/boot_root.hpp>
#include <kernel/memory.hpp>
#include <kernel/mount_namespace.hpp>
#include <kernel/ext2.hpp>
#include <tunix/mount.h>
#include <new>

namespace kernel::vfs {
const block::Device* boot_root_candidate(unsigned& partition) {
#if TUNIX_ROOT_DISK
    static_assert(!TUNIX_ROOT_NVME || TUNIX_ROOT_UNIT > 0);
    static_assert(TUNIX_ROOT_UNIT >= 0 && TUNIX_ROOT_UNIT < UINT32_MAX);
    static_assert(TUNIX_ROOT_PARTITION > 0 && TUNIX_ROOT_PARTITION <= UINT32_MAX);
    static_assert(TUNIX_ROOT_SEGMENT >= 0 && TUNIX_ROOT_SEGMENT <= 65535);
    static_assert(TUNIX_ROOT_BUS >= -1 && TUNIX_ROOT_BUS <= 255);
    static_assert(TUNIX_ROOT_SLOT >= 0 && TUNIX_ROOT_SLOT < 32);
    static_assert(TUNIX_ROOT_FUNCTION >= 0 && TUNIX_ROOT_FUNCTION < 8);
    const block::Selector selector{
        TUNIX_ROOT_NVME ? block::Transport::nvme :
        TUNIX_ROOT_USB ? block::Transport::usb : block::Transport::ahci,
        TUNIX_ROOT_UNIT, TUNIX_ROOT_BUS >= 0, TUNIX_ROOT_SEGMENT,
        uint8_t(TUNIX_ROOT_BUS), TUNIX_ROOT_SLOT, TUNIX_ROOT_FUNCTION};
    partition = TUNIX_ROOT_PARTITION;
    return block::select(selector);
#else
    partition = 0;
    return nullptr;
#endif
}

long boot_fstab(const block::Device& device, unsigned partition, char* out, size_t capacity,
                size_t& bytes) {
    partition::ReadOnlyView reader;
    if (auto error = reader.open_partition(device, partition))
        return error;
    auto* storage = memory::allocate(sizeof(ext2::Workspace), alignof(ext2::Workspace));
    if (!storage)
        return -TU_ENOMEM;
    auto* work = new (storage) ext2::Workspace{};
    ext2::Volume volume;
    // The unclean flag alone must not hide the policy requesting repair.
    // Geometry, feature, directory and inode validation still apply.
    auto error = volume.open(reader.reader(), *work, true);
    ext2::Inode root, etc, file;
    if (!error)
        error = volume.inode(2, root);
    if (!error)
        error = volume.lookup(root, "etc", etc);
#if TUNIX_HARDWARE_SURVEY
    if (!error) {
        // Check the marker through the unmounted candidate before signed init
        // can invoke fsck or activate the writable root.
        ext2::Inode marker;
        char source[64]{};
        char identity[37]{};
        if (!memory::boot_information().root_source(source, sizeof(source)) ||
            source[9 + 36] ||
            volume.lookup(etc, "tunix-survey-id", marker) ||
            (marker.mode & TU_S_IFMT) != TU_S_IFREG || marker.size != sizeof(identity) ||
            volume.read(marker, 0, identity, sizeof(identity)) || identity[36] != '\n')
            error = -TU_EINVAL;
        for (unsigned i = 0; !error && i < 36; ++i)
            if (!source[9 + i] || source[9 + i] != identity[i])
                error = -TU_EINVAL;
    }
    if (error == -TU_ENOENT)
        error = -TU_EINVAL;
#endif
    if (!error)
        error = volume.lookup(etc, "fstab", file);
    if (error == -TU_ENOENT) {
        bytes = 0; // Legacy root without a table: normal mount admission, no automatic repair.
        error = 0;
    } else if (!error) {
        if ((file.mode & TU_S_IFMT) != TU_S_IFREG || file.size > capacity)
            error = -TU_EINVAL;
        else {
            bytes = size_t(file.size);
            error = volume.read(file, 0, out, bytes);
        }
    }
    work->~Workspace();
    memory::deallocate(work);
    return error;
}

long activate_boot_root(const block::Device& device, unsigned partition, unsigned options) {
    auto* storage = memory::allocate(sizeof(ext2::Filesystem), alignof(ext2::Filesystem));
    if (!storage)
        return -TU_ENOMEM;
    auto* filesystem = new (storage) ext2::Filesystem;
    auto error = (options & TU_MOUNT_RO)
                     ? filesystem->open_readonly(device, partition, options & TU_MOUNT_NOSUID)
                     : filesystem->open_writable(device, partition, options & TU_MOUNT_NOSUID);
    if (!error)
        error = initialize_boot_namespace(filesystem->root(), mount_policy_flags(options));
    if (error) {
        (void)filesystem->close();
        filesystem->~Filesystem();
        memory::deallocate(filesystem);
        return error;
    }
    KLOG(info, "root",
         "ext2 root active; devfs=/dev embedded=/recovery init=authenticated-embedded");
    return 0;
}
}
