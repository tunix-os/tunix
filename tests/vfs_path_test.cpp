#include <kernel/vfs_nodes.hpp>
#include <kernel/debug.hpp>
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <vector>

namespace kernel::debug {
[[noreturn]] void panic(const char*, const char*) {
    std::abort();
}
}

using namespace kernel::vfs;

namespace {
unsigned dead_entries, dead_nodes, dead_mounts;

void destroy(Dentry* entry) {
    ++dead_entries;
    delete entry;
}

void destroy(Node* node) {
    ++dead_nodes;
    delete node;
}

void destroy(Mount* mount) {
    ++dead_mounts;
    delete mount;
}

Node* inode(Mount* mount) {
    retain(*mount);
    auto* node = new Node{};
    node->mount = mount;
    node->destroy = destroy;
    return node;
}

Path child(Node* node, const Path& parent) {
    retain(*node);
    if (parent)
        retain(*parent);
    auto* entry = new Dentry{"name", parent.get(), node};
    entry->destroy = destroy;
    return Path::adopt(entry);
}
}

int main() {
    auto* mount = new Mount{};
    mount->destroy = destroy;
    auto* node = inode(mount);
    auto parent = child(node, {});
    auto file = child(node, parent);
    release(node);
    release(mount);
    // Namespace ownership disappears; the open file pins its ancestry/inode/mount.
    parent.reset();
    assert(!dead_entries && !dead_nodes && !dead_mounts);
    std::vector<std::thread> workers;
    for (unsigned n = 0; n < 8; ++n)
        workers.emplace_back([&] {
            for (unsigned i = 0; i < 10000; ++i) {
                Path pin(file), moved(static_cast<Path&&>(pin));
                assert(!pin && moved);
                pin = moved;
                moved = static_cast<Path&&>(moved); // Self move preserves ownership.
                pin = pin;
            }
        });
    for (auto& worker : workers)
        worker.join();
    file.reset();
    assert(dead_entries == 2 && dead_nodes == 1 && dead_mounts == 1);

    // One last cwd pin can release deep detached ancestry without recursion.
    mount = new Mount{};
    mount->destroy = destroy;
    node = inode(mount);
    Path tip;
    for (unsigned i = 0; i < 20000; ++i)
        tip = child(node, tip);
    release(node);
    release(mount);
    tip.reset();
    assert(dead_entries == 20002 && dead_nodes == 2 && dead_mounts == 2);
    std::puts("PASS: owning VFS paths, concurrent pins, detached ancestry and exact reclamation");
}
