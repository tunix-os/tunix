// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/block_observation.hpp>
#include <kernel/ext2_vfs.hpp>
#include <kernel/debug.hpp>
#include <kernel/heap.hpp>
#include <kernel/console.hpp>
#include <kernel/file_cache.hpp>
#include <kernel/owned_array.hpp>
#include <kernel/task_resources.hpp>
#include <new>
#include <kernel/user_memory.hpp>
#include <tunix/mount.h>

namespace kernel::ext2 {
void boot_test() {
#if TUNIX_EXT2_TEST
    auto require = [](bool ok, unsigned line = __builtin_LINE()) {
        if (!ok) {
            console::printf("ext2-test: failed line=%u\n", uint64_t(line));
            debug::panic("ext2-test", "mount/lifetime contract");
        }
    };

    {
        // Exercise a real partially filled snapshot, with no production failpoint.
        // Initial owner pins keep these synthetic immutable objects on this stack
        // until every queued destructor has completed.
        vfs::Filesystem backend{};
        backend.image_read = [](const vfs::Node&, uint64_t offset, void* out,
                                size_t bytes) -> long {
            if (offset)
                return -TU_EIO;
            auto* data = static_cast<uint8_t*>(out);
            for (size_t i = 0; i < bytes; ++i)
                data[i] = 0x5a;
            return 0;
        };
        vfs::Mount mount{};
        mount.filesystem = &backend;
        vfs::Node node{};
        node.mount = &mount;
        node.mode = TU_S_IFREG | 0755;
        node.bytes = 8192;
        vfs::Dentry entry{};
        entry.node = &node;
        vfs::Path source(&entry);
        const uint8_t sentinel[] = {1, 2};
        vfs::Image output(sentinel, sentinel + sizeof(sentinel));
        require(vfs::snapshot(source, 1001, output) == -TU_EIO && output.data() == sentinel);
        vfs::drain_images();
        require(!vfs::image_statistics().objects && entry.references == 2);
        node.bytes = task_resource::limits().bytes;
        require(vfs::snapshot(source, 1001, output) == -TU_ENOMEM && output.data() == sentinel);
        const auto partial_read = backend.image_read;
        backend.image_read = [](const vfs::Node&, uint64_t offset, void* out,
                                size_t bytes) -> long {
            __builtin_memset(out, uint8_t(offset / 4096), bytes);
            return 0;
        };
        node.bytes = 17 * 1024 * 1024 + 1;
        require(!vfs::snapshot(source, 1001, output) && output.size() == node.bytes);
        uint8_t byte;
        require(!output.read(4096, &byte, 1) && byte == 1);
        require(!output.read(node.bytes - 1, &byte, 1) && byte == uint8_t((node.bytes - 1) / 4096));
        OwnedArray<vfs::Image> copies;
        require(copies.allocate(80));
        node.bytes = 4096;
        for (auto& image : copies)
            require(!vfs::snapshot(source, 1001, image) && image.size() == node.bytes);
        require(vfs::image_statistics().objects == copies.size + 1);
        copies.reset();
        output.reset();
        vfs::drain_images();
        require(!vfs::image_statistics().objects && !vfs::image_statistics().bytes);
        backend.image_read = partial_read;
        node.bytes = 0;
        require(vfs::snapshot(source, 1001, output) == -TU_ENOEXEC);
        // Lazy source I/O failures become object faults (SIGBUS), rather than
        // invalid-address faults or silently zero-filled executable bytes.
        node.bytes = 8192;
        backend.image_begin = [](const vfs::Node& node, const security::Credentials*, unsigned,
                                 vfs::ImageMetadata& metadata) -> long {
            metadata = {node.bytes, node.mode, 0, 0, true};
            return 0;
        };
        backend.image_end = [](const vfs::Node&) {};
        require(!vfs::snapshot(source, 1001, output, nullptr, 4, true));
        auto* failed = user::create_space();
        require(failed &&
                user::map_image(*failed, 0x40000000, 8192, user::read, output, 0, 8192, 0));
        require(user::resolve_fault_result(*failed, 0x40001000, 4) ==
                    user::FaultResult::backing_allocation &&
                !failed->page_count);
        user::release_space(*failed);
        output.reset();
        vfs::drain_images();
        require(!vfs::image_statistics().objects);
    }

    {
        // Distinct boot-long spans model the embedded cache after its former
        // table would have filled. Repeated opens must share one cache owner.
        static const uint8_t embedded[4096 + 160]{};
        for (unsigned i = 0; i < 160; ++i) {
            vfs::Image image(embedded + i, embedded + i + 4096, {}, true);
            auto* cache = image.page_cache();
            require(cache && cache == image.page_cache());
        }
        vfs::Image last(embedded + 159, embedded + 159 + 4096, {}, true);
        cache::FramePin pin;
        require(!last.pin_page(0, pin) && bool(pin));
    }
    console::write("ext2: copied image budget and 160 embedded cache identities passed\n");

    struct Scratch {
        partition::Workspace workspace;
        partition::Catalog catalog;
        char data[32];
    };

    auto* memory = kernel::memory::allocate(sizeof(Scratch), alignof(Scratch));
    require(memory);
    auto* scratch = new (memory) Scratch{};
    auto* disk = block::device(0);
    partition::ReadOnlyView whole;
    require(disk && !whole.open_disk(*disk));
    require(whole.discover(scratch->workspace, scratch->catalog) == partition::Error::none &&
            scratch->catalog.count == 1);
    // Exercise the same VFS contract on either on-disk format. Detect only
    // the fixture family here. Normal mount admission validates the whole ABI.
    const auto& entry = scratch->catalog.entries[0];
    uint8_t incompat;
    require(!whole.read(entry.first * whole.reader().sector_bytes + 1024 + 96, &incompat, 1));
    const auto format = (incompat & ext4::extents) ? Format::ext4 : Format::ext2;
    vfs::Path covered;
    require(!vfs::resolve(vfs::root(), "/mnt", covered));
    auto* files = vfs::create_files();
    require(files);
    vfs::File* retained = nullptr;
    auto* space = user::create_space();
    require(space);
    user::Space* child = nullptr;
    {
        Filesystem fs;
        require(!fs.open(whole, entry, format) && !fs.attach(covered));
        vfs::Path a, b;
        require(!vfs::resolve(vfs::root(), "/mnt/hello", a));
        tunix_fs_info allocation;
        require(!vfs::information(a, allocation) && allocation.block_bytes &&
                allocation.blocks >= allocation.blocks_free &&
                allocation.blocks_free >= allocation.blocks_available &&
                allocation.inodes >= allocation.inodes_free && (allocation.flags & TU_FS_READONLY));
        require(!vfs::resolve(vfs::root(), "/mnt/hard", b) && a->node == b->node);
        const auto fd = vfs::open(*files, vfs::root(), "/mnt/hello", TU_O_RDONLY);
        require(fd >= 0 && !vfs::get(*files, fd, TU_RIGHT_READ, retained));
        require(!vfs::close(*files, fd));
        vfs::Path payload;
        require(!vfs::resolve(vfs::root(), "/mnt/payload", payload));
        vfs::Image image;
        require(!vfs::snapshot(payload, 1001, image, nullptr, 4, true));
        require(!image.data() && user::image_mapping_self_test(image));
        // Repeated lazy admission reauthorizes but shares one charged incarnation.
        const auto charged = vfs::image_statistics().objects;
        vfs::Image reused[20];
        for (auto& view : reused)
            require(!vfs::snapshot(payload, 1001, view, nullptr, 4, true));
        require(vfs::image_statistics().objects == charged);
        for (auto& view : reused)
            view.reset();
        console::write(
            "ext2-test: independent image PFNs, private COW, zero tails and lazy split passed\n");
        console::write(
            "ext2-test: image reclaim, refault, 300 spaces, wait pins and fault races passed\n");
        require(user::map_image(*space, 0x10000000, 0x102000, user::read | user::write, image, 0,
                                image.size(), 0));
        image.reset();
        require(user::protect(*space, 0x10001000, 4096, user::read));
        child = user::fork_space(*space);
        require(child);
        require(user::unmap(*space, 0x10000000, 0x102000));
        user::release_space(*space);
        vfs::drain_images();
        fs.reset();
    }
    whole.reset();
    block::Io flush;
    require(block::submit(*disk, {block::Operation::flush, 0, 0, 0}, nullptr, flush) ==
            block::Error::busy);
    vfs::Transfer transfer{scratch,
                           [](void* p, size_t offset, const void* data, size_t bytes) {
                               auto* s = static_cast<Scratch*>(p);
                               if (offset > sizeof(s->data) || bytes > sizeof(s->data) - offset)
                                   return false;
                               for (size_t i = 0; i < bytes; ++i)
                                   s->data[offset + i] = static_cast<const char*>(data)[i];
                               return true;
                           },
                           nullptr};
    require(vfs::read(*retained, transfer, 32) == 25);
    vfs::put(retained);
    vfs::release(files);
    require(block::submit(*disk, {block::Operation::flush, 0, 0, 0}, nullptr, flush) ==
            block::Error::busy);
    // Fault previously untouched bytes after detach, parent teardown and split.
    uint8_t byte = 0;
    constexpr size_t offset = 1024 * 1024 + 111;
    require(user::copy_from(*child, &byte, 0x10000000 + offset, 1) &&
            byte == uint8_t(offset * 13 + offset / 257));
    user::release_space(*child);
    vfs::drain_images();
    require(!vfs::image_statistics().objects && !vfs::image_statistics().bytes);
    require(block::submit(*disk, {block::Operation::flush, 0, 0, 0}, nullptr, flush) ==
            block::Error::none);
    require(block::wait(flush) == block::Error::none && block::release(flush));
#if !TUNIX_EXT2_WRITE_TEST
    require(!whole.open_disk(*disk));
#endif
#if TUNIX_EXT2_WRITE_TEST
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
        require(!temporary.open_writable(*disk, entry.number, true, format));
        require(observation().identity &&
                observation().filesystem == (format == Format::ext4 ? TU_FS_EXT4 : TU_FS_EXT2) &&
                !(observation().flags & TU_PART_MOUNTED));
        require(!temporary.attach(covered));
        require(observation().flags & TU_PART_MOUNTED);
        vfs::Path held;
        require(!vfs::resolve(vfs::root(), "/mnt/hello", held));
        require(temporary.close() == -TU_EBUSY);
        require(observation().flags & TU_PART_MOUNTED);
        held.reset();
        auto* opened = vfs::create_files();
        require(opened);
        const auto descriptor = vfs::open(*opened, vfs::root(), "/mnt/hello", TU_O_RDONLY);
        require(descriptor >= 0 && temporary.close() == -TU_EBUSY);
        require(!vfs::close(*opened, descriptor));
        vfs::release(opened);
        require(!vfs::resolve(vfs::root(), "/mnt/hello", held));
        vfs::Image retained_image;
        require(!vfs::snapshot(held, 0, retained_image));
        held.reset();
        require(temporary.close() == -TU_EBUSY);
        retained_image.reset();
        vfs::drain_images();
        require(!temporary.close());
        require(!observation().identity);
        // Namespace withdrawal is earlier than final file/media retirement.
        require(!temporary.open_writable(*disk, entry.number, true, format) &&
                !temporary.attach(covered));
        auto* detached_files = vfs::create_files();
        require(detached_files);
        const auto detached_fd = vfs::open(*detached_files, vfs::root(), "/mnt/hello", TU_O_RDONLY);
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
        require(!clean.open(checked, entry, format));
    }
    console::write("ext2-test: busy unmount and clean reopen passed\n");
#endif
    auto* backing = kernel::memory::allocate(sizeof(Filesystem), alignof(Filesystem));
    require(backing);
    auto* fs = new (backing) Filesystem;
#if TUNIX_EXT2_WRITE_TEST
    require(!fs->open_writable(*disk, entry.number, !TUNIX_PRIV_EXEC_TEST, format) &&
            !fs->attach(covered));
    if (format == Format::ext4) {
        const auto mode = fs->root()->node->mount->filesystem_options & TU_MOUNT_DATA_MASK;
        const auto* name = mode == TU_MOUNT_DATA_JOURNAL     ? "journal"
                           : mode == TU_MOUNT_DATA_WRITEBACK ? "writeback"
                           : mode == TU_MOUNT_DATA_ORDERED   ? "ordered"
                                                             : "none";
        console::printf("ext4-test: effective data=%s\n", name);
    }
#else
    require(!fs->open(whole, entry, format) && !fs->attach(covered));
#endif
#if TUNIX_DISK_EXEC_TEST
    // Test-only second mount supplies the native linker's fixed /lib namespace.
    vfs::Path library;
    require(!vfs::resolve(vfs::root(), "/lib", library));
    auto* library_backing = kernel::memory::allocate(sizeof(Filesystem), alignof(Filesystem));
    require(library_backing);
    auto* library_fs = new (library_backing) Filesystem;
#if TUNIX_LX_WORKER_TEST
    // The Linux fixture supplies a separate disposable volume for /work.
    // Only the marked fixture can ever be opened for writing. Leave the
    // runtime and all of the test executables on the first disk read-only.
    auto* secondary = block::device(1);
    partition::ReadOnlyView probe;
    constexpr char marker[] = "tunix-lx-work";
    char found[sizeof(marker)];
    require(secondary && !probe.open_disk(*secondary) && !probe.read(0, found, sizeof(found)));
    for (size_t i = 0; i < sizeof(marker); ++i)
        require(found[i] == marker[i]);
    require(probe.discover(scratch->workspace, scratch->catalog) == partition::Error::none &&
            scratch->catalog.count == 1);
    probe.reset();
    require(
        !library_fs->open_writable(*secondary, scratch->catalog.entries[0].number, true, format) &&
        !library_fs->attach(library));
#else
    require(!library_fs->open(whole, entry, format) && !library_fs->attach(library));
#endif
#endif
    scratch->~Scratch();
    kernel::memory::deallocate(scratch);
    console::write(
        "image-test: lazy fork/split backing, detached media, budgets and reclamation passed\n");
    console::write("ext2-test: hard-link identity and retained media lifetime passed\n");
#endif
}
}
