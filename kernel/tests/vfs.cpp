// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/vfs.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <kernel/console.hpp>
#include <new>

#if TUNIX_SELF_TESTS
namespace kernel::vfs {
namespace {
struct Tree {
    Mount mount{};
    SpinLock lock;
    Dentry* child = nullptr; // Directory publication owns one reference.
};

unsigned freed_entries, freed_nodes, freed_mounts;

void require(bool value) {
    if (!value)
        debug::panic("vfs-test", "owning namespace regression");
}

template <class T> T* allocate() {
    auto* bytes = memory::allocate(sizeof(T), alignof(T));
    require(bytes);
    return new (bytes) T{};
}

void destroy_entry(Dentry* entry) {
    __atomic_add_fetch(&freed_entries, 1u, __ATOMIC_RELAXED);
    require(memory::deallocate(entry));
}

void destroy_node(Node* node) {
    __atomic_add_fetch(&freed_nodes, 1u, __ATOMIC_RELAXED);
    require(memory::deallocate(node));
}

Node* inode(Tree& tree, uint32_t mode, const Operations* operations) {
    auto* node = allocate<Node>();
    node->mount = &tree.mount;
    retain(tree.mount);
    node->mode = mode;
    node->inode = mode;
    node->operations = operations;
    node->destroy = destroy_node;
    return node;
}

Dentry* entry(Tree& tree, Dentry* parent, uint32_t mode, const char* name,
              const Operations* operations) {
    auto* result = allocate<Dentry>();
    result->name = name;
    result->parent = parent ? parent : result;
    if (parent)
        retain(*parent);
    result->node = inode(tree, mode, operations); // Transfer the initial inode owner.
    result->destroy = destroy_entry;
    return result;
}

long lookup(Dentry& directory, const char* name, Path& result) {
    auto& tree = *reinterpret_cast<Tree*>(directory.node->mount);
    LockedIrq guard(tree.lock);
    if (!tree.child)
        return -TU_ENOENT;
    size_t i = 0;
    while (name[i] && name[i] == tree.child->name[i])
        ++i;
    if (name[i] != tree.child->name[i])
        return -TU_ENOENT;
    result = Path(tree.child); // Acquire before releasing the publication lock.
    return 0;
}

const Filesystem filesystem{"lifetime-test", lookup, nullptr};
const Operations operations{
    [](File&, Transfer& transfer, size_t bytes) -> long {
        const char value = 'x';
        return !bytes ? 0 : transfer.out(transfer.context, 0, &value, 1) ? 1 : -TU_EFAULT;
    },
    nullptr, nullptr, nullptr};
}

void namespace_self_test() {
    auto* tree = allocate<Tree>();
    tree->mount.filesystem = &filesystem;
    tree->mount.destroy = [](Mount* mount) {
        __atomic_add_fetch(&freed_mounts, 1u, __ATOMIC_RELAXED);
        auto* tree = reinterpret_cast<Tree*>(mount);
        tree->~Tree();
        require(memory::deallocate(tree));
    };
    auto base = Path::adopt(entry(*tree, nullptr, TU_S_IFDIR | 0555, "", &operations));
    tree->mount.root = base.get();
    char name[TU_NAME_MAX + 1];
    for (size_t i = 0; i < TU_NAME_MAX; ++i)
        name[i] = 'n';
    name[TU_NAME_MAX] = 0;
    tree->child = entry(*tree, base.get(), TU_S_IFREG | 0444, name, &operations);
    auto* files = create_files();
    require(files);
    const auto fd = open(*files, base, name, TU_O_RDONLY);
    require(fd >= 0);
    File* held = nullptr;
    require(!get(*files, fd, TU_RIGHT_READ, held));
    // Cross the inline reservation and descriptor table leaf boundaries.
    constexpr unsigned batch = initial_descriptors + 3;
    Reservation reservation;
    require(reserve_descriptors(*files, TU_OPEN_MAX + 1, reservation) == -TU_EMFILE);
    require(!reservation.count);
    require(!reserve_descriptors(*files, batch, reservation));
    for (unsigned i = 0; i < batch; ++i) {
        File* reserved = nullptr;
        require(reservation.slots()[i] == fd + 1 + i);
        require(get(*files, reservation.slots()[i], 0, reserved) == -TU_EBADF);
    }
    cancel_descriptors(*files, reservation);
    require(!reservation.count);
    require(!reserve_descriptors(*files, batch, reservation));
    Descriptor entries[batch]{};
    for (auto& descriptor : entries)
        descriptor = {held, TU_RIGHT_READ, true};
    require(commit_descriptors(*files, reservation, entries) && !reservation.count);
    for (unsigned i = 0; i < batch; ++i) {
        File* committed = nullptr;
        require(!get(*files, fd + 1 + i, TU_RIGHT_READ, committed) && committed == held);
        put(committed);
        require(!close(*files, fd + 1 + i));
    }
    console::write("vfs: variable descriptor reservation, rollback and commit passed\n");
    auto* published = tree->child;
    {
        LockedIrq guard(tree->lock);
        tree->child = nullptr;
    }
    release(published);
    Path missing;
    require(resolve(base, name, missing) == -TU_ENOENT);
    require(!close(*files, fd));
    release(files);
    base.reset();
    release(&tree->mount); // Only the in-flight open description now owns the graph.
    require(!freed_entries && !freed_nodes && !freed_mounts);
    char output = 0;
    Transfer transfer{&output,
                      [](void* p, size_t, const void* input, size_t bytes) {
                          *static_cast<char*>(p) = *static_cast<const char*>(input);
                          return bytes == 1;
                      },
                      nullptr};
    require(read(*held, transfer, 1) == 1 && output == 'x');
    put(held);
    require(freed_entries == 2 && freed_nodes == 2 && freed_mounts == 1);
    console::write("vfs: open/unlink, close-during-I/O and namespace reclamation passed\n");
}
}
#endif
