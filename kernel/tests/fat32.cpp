// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/block_observation.hpp>
#include <kernel/fat32_vfs.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <kernel/console.hpp>
#include <new>

namespace kernel::fat32 {
void boot_test() {
#if TUNIX_FAT32_TEST
    auto require = [](bool value) {
        if (!value)
            debug::panic("fat32-test", "VFS or lifetime failure");
    };

    struct Scratch {
        partition::Workspace work;
        partition::Catalog catalog;
        tunix_dirent record;
        char bytes[4096];
    };

    auto* memory = kernel::memory::allocate(sizeof(Scratch), alignof(Scratch));
    require(memory);
    auto* scratch = new (memory) Scratch{};
    partition::ReadOnlyView whole;
    auto* disk = block::device(0);
    require(disk && !whole.open_disk(*disk));
    require(whole.discover(scratch->work, scratch->catalog) == partition::Error::none);
    require(scratch->catalog.count == 1);
    vfs::Path covered;
    require(!vfs::resolve(vfs::root(), "/mnt", covered));
    auto* files = vfs::create_files();
    require(files);
    vfs::File* retained = nullptr;
    {
        Filesystem filesystem;
        require(!filesystem.open(whole, scratch->catalog.entries[0]));
        require(!filesystem.attach(covered));
        vfs::Path a, b;
        require(!vfs::resolve(vfs::root(), "/mnt/Long file name.txt", a));
        require(!vfs::resolve(vfs::root(), "/mnt/LONGFI~1.TXT", b));
        require(a->node == b->node);
        vfs::Path subdir;
        require(!vfs::resolve(vfs::root(), "/mnt/subdir", subdir));
        auto nested = vfs::namespace_root(0xfaf0);
        require(bool(nested));
        vfs::MountBinding nested_binding;
        require(!nested_binding.attach(subdir, nested));
        vfs::Path nested_path;
        require(!vfs::resolve(vfs::root(), "/mnt/subdir", nested_path) &&
                nested_path.get() == nested.get());
        nested_path.reset();
        nested_binding.detach();
        const auto dirfd = vfs::open(*files, vfs::root(), "/mnt", TU_O_RDONLY | TU_O_DIRECTORY);
        vfs::File* directory = nullptr;
        require(dirfd >= 0 && !vfs::get(*files, dirfd, TU_RIGHT_READ, directory));
        vfs::Transfer record{scratch,
                             [](void* p, size_t, const void* data, size_t n) {
                                 if (n != sizeof(tunix_dirent))
                                     return false;
                                 static_cast<Scratch*>(p)->record =
                                     *static_cast<const tunix_dirent*>(data);
                                 return true;
                             },
                             nullptr};
        vfs::Transfer fault{nullptr, [](void*, size_t, const void*, size_t) { return false; },
                            nullptr};
        require(vfs::entries(*directory, record, sizeof(tunix_dirent)) == sizeof(tunix_dirent));
        require(vfs::entries(*directory, record, sizeof(tunix_dirent)) == sizeof(tunix_dirent));
        // Fail after the backend advances past its first disk record. Retrying
        // must rescan from the unchanged public cookie, not skip that record.
        require(vfs::entries(*directory, fault, sizeof(tunix_dirent)) == -TU_EFAULT);
        require(vfs::entries(*directory, record, sizeof(tunix_dirent)) == sizeof(tunix_dirent));
        require(scratch->record.d_name[0] == 'H' && scratch->record.d_name[1] == 'E');
        vfs::put(directory);
        require(!vfs::close(*files, dirfd));
        require(vfs::open(*files, vfs::root(), "/mnt/hello.txt", TU_O_WRONLY) == -TU_EROFS);
        const auto fd = vfs::open(*files, vfs::root(), "/mnt/hello.txt", TU_O_RDONLY);
        require(fd >= 0 && !vfs::get(*files, fd, TU_RIGHT_READ, retained));
        require(!vfs::close(*files, fd)); // In-flight operation retains everything.
        filesystem.reset();
    }
    whole.reset();
    block::Io blocked;
    require(block::submit(*block::device(0), {block::Operation::flush, 0, 0, 0}, nullptr,
                          blocked) == block::Error::busy);
    const vfs::Transfer transfer{scratch,
                                 [](void* p, size_t off, const void* data, size_t n) {
                                     if (off + n > sizeof(Scratch::bytes))
                                         return false;
                                     auto* s = static_cast<Scratch*>(p);
                                     const auto* b = static_cast<const char*>(data);
                                     for (size_t i = 0; i < n; ++i)
                                         s->bytes[off + i] = b[i];
                                     return true;
                                 },
                                 nullptr};
    auto copying = transfer;
    require(vfs::read(*retained, copying, 4096) == sizeof("Hello from FAT32 on disk!\n") - 1);
    vfs::put(retained);
    vfs::release(files);
    require(block::submit(*block::device(0), {block::Operation::flush, 0, 0, 0}, nullptr,
                          blocked) == block::Error::none);
    require(block::wait(blocked) == block::Error::none && block::release(blocked));
#if TUNIX_FAT32_WRITE_TEST
    {
        auto observation = [&] {
            struct tunix_hardware_query query{};
            query.kind = TU_HARDWARE_PARTITION;
            do {
                require(!block::observation::query(query));
                for (unsigned i = 0; i < query.count; ++i)
                    if (query.records.partitions[i].disk == 1 &&
                        query.records.partitions[i].number == 1)
                        return query.records.partitions[i];
            } while (query.count);
            return tunix_partition_record{};
        };
        Filesystem temporary;
        require(!temporary.open_writable(*disk, 1));
        require(observation().identity && observation().filesystem == TU_FS_FAT32 &&
                !(observation().flags & TU_PART_MOUNTED));
        require(!temporary.attach(covered));
        require(observation().flags & TU_PART_MOUNTED);
        vfs::Path held;
        require(!vfs::resolve(vfs::root(), "/mnt/hello.txt", held));
        require(temporary.close() == -TU_EBUSY);
        require(observation().flags & TU_PART_MOUNTED);
        held.reset();
        auto* opened = vfs::create_files();
        require(opened);
        const auto descriptor = vfs::open(*opened, vfs::root(), "/mnt/hello.txt", TU_O_RDONLY);
        require(descriptor >= 0 && temporary.close() == -TU_EBUSY);
        require(!vfs::close(*opened, descriptor));
        vfs::release(opened);
        require(!temporary.close());
        require(!observation().identity);
        // Namespace withdrawal is earlier than final file/media retirement.
        require(!temporary.open_writable(*disk, 1) && !temporary.attach(covered));
        auto* detached_files = vfs::create_files();
        require(detached_files);
        const auto detached_fd =
            vfs::open(*detached_files, vfs::root(), "/mnt/hello.txt", TU_O_RDONLY);
        require(detached_fd >= 0);
        const auto retained_identity = observation().identity;
        temporary.reset();
        require(observation().identity == retained_identity &&
                !(observation().flags & TU_PART_MOUNTED));
        require(!vfs::close(*detached_files, detached_fd));
        vfs::release(detached_files);
        require(!observation().identity);
        partition::ReadOnlyView checked;
        require(!checked.open_disk(*disk));
        Filesystem clean;
        require(!clean.open(checked, scratch->catalog.entries[0]));
    }
    console::write("fat32-test: busy unmount and clean reopen passed\n");
#endif
    auto* backing = kernel::memory::allocate(sizeof(Filesystem), alignof(Filesystem));
    require(backing);
    auto* persistent = new (backing) Filesystem; // Explicit boot owner for userspace qualification.
#if TUNIX_FAT32_WRITE_TEST
    require(!persistent->open_writable(*disk, 1) && !persistent->attach(covered));
#else
    require(!whole.open_disk(*disk));
    require(!persistent->open(whole, scratch->catalog.entries[0]) && !persistent->attach(covered));
#endif
    scratch->~Scratch();
    kernel::memory::deallocate(scratch);
    console::write("fat32-test: mounted read-only disk and retained open-file lifetime passed\n");
#endif
}
}
