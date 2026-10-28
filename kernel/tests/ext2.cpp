#include <kernel/ext2_vfs.hpp>
#include <kernel/debug.hpp>
#include <kernel/heap.hpp>
#include <kernel/console.hpp>
#include <new>

namespace kernel::ext2 {
void boot_test() {
#if TUNIX_EXT2_TEST
    auto require = [](bool ok) {
        if (!ok)
            debug::panic("ext2-test", "mount/lifetime contract");
    };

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
    require(partition::discover(whole.reader(), scratch->workspace, scratch->catalog) ==
                partition::Error::none &&
            scratch->catalog.count == 1);
    vfs::Path covered;
    require(!vfs::resolve(vfs::root(), "/mnt", covered));
    auto* files = vfs::create_files();
    require(files);
    vfs::File* retained = nullptr;
    {
        Filesystem fs;
        require(!fs.open(whole, scratch->catalog.entries[0]) && !fs.attach(covered));
        vfs::Path a, b;
        require(!vfs::resolve(vfs::root(), "/mnt/hello", a));
        require(!vfs::resolve(vfs::root(), "/mnt/hard", b) && a->node == b->node);
        const auto fd = vfs::open(*files, vfs::root(), "/mnt/hello", TU_O_RDONLY);
        require(fd >= 0 && !vfs::get(*files, fd, TU_RIGHT_READ, retained));
        require(!vfs::close(*files, fd));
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
            block::Error::none);
    require(block::wait(flush) == block::Error::none && block::release(flush));
    require(!whole.open_disk(*disk));
    auto* backing = kernel::memory::allocate(sizeof(Filesystem), alignof(Filesystem));
    require(backing);
    auto* fs = new (backing) Filesystem;
    require(!fs->open(whole, scratch->catalog.entries[0]) && !fs->attach(covered));
    scratch->~Scratch();
    kernel::memory::deallocate(scratch);
    console::write("ext2-test: hard-link identity and retained media lifetime passed\n");
#endif
}
}
