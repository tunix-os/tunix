// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/vfs_nodes.hpp>
#include <kernel/debug.hpp>
#include <atomic>
#include <algorithm>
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
unsigned dead_entries, dead_nodes, dead_mounts, dead_views;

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

MountView* view(const Path& root, const Path& covered, uint64_t identity) {
    auto* result = new MountView{};
    result->backing = root->node->mount;
    result->root = root.get();
    retain(*result->root);
    ++result->backing->retained_views;
    result->covered = covered;
    result->identity = identity;
    result->destroy = [](MountView* value) {
        ++dead_views;
        delete value;
    };
    return result;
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
    const auto first_identity = new_filesystem_identity();
    assert(first_identity >= (uint64_t(1) << 32));
    std::vector<uint64_t> identities(100000);
    std::vector<std::thread> identity_workers;
    for (unsigned n = 0; n < 8; ++n)
        identity_workers.emplace_back([&, n] {
            for (unsigned i = n; i < identities.size(); i += 8)
                identities[i] = new_filesystem_identity();
        });
    for (auto& worker : identity_workers)
        worker.join();
    std::sort(identities.begin(), identities.end());
    for (unsigned i = 0; i < identities.size(); ++i)
        assert(identities[i] == first_identity + 1 + i);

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
    // Identical inode/dentry backing can have distinct namespace attachments.
    mount = new Mount{};
    mount->destroy = destroy;
    node = inode(mount);
    auto root = child(node, {});
    auto* first_view = view(root, {}, 1);
    auto* second_view = view(root, {}, 2);
    Path first(*first_view, root.get()), second(*second_view, root.get());
    assert(first.get() == second.get() && !first.same_location(second));
    assert(first.same_location(first.within(root.get())));
    assert(!first.within(nullptr) && !first.within(nullptr).view());
    retain(*root);
    auto adopted = Path::adopt(*first_view, root.get());
    assert(adopted.same_location(first));
    adopted.reset();
    release(first_view);
    release(second_view);
    root.reset();
    release(node);
    release(mount);
    workers.clear();
    for (unsigned n = 0; n < 8; ++n)
        workers.emplace_back([&] {
            for (unsigned i = 0; i < 10000; ++i) {
                Path pin(first), moved(static_cast<Path&&>(pin));
                assert(!pin && !pin.view() && moved.same_location(first));
                pin = second;
                moved.swap(pin);
                assert(moved.same_location(second) && pin.same_location(first));
                pin = static_cast<Path&&>(pin);
                assert(pin.same_location(first));
            }
        });
    for (auto& worker : workers)
        worker.join();
    first.reset();
    assert(dead_views == 1 && dead_mounts == 2);
    second.reset();
    assert(dead_views == 2 && dead_mounts == 3 && dead_nodes == 3 && dead_entries == 20003);

    // A detached child attachment keeps the exact covered parent view alive,
    // including its backing, after all namespace publication owners disappear.
    Path covered;
    for (unsigned i = 0; i < 2; ++i) {
        mount = new Mount{};
        mount->destroy = destroy;
        node = inode(mount);
        root = child(node, {});
        auto* attachment = view(root, covered, 3 + i);
        covered = Path(*attachment, root.get());
        release(attachment);
        root.reset();
        release(node);
        release(mount);
    }
    assert(dead_views == 2 && dead_mounts == 3);
    assert(covered.view()->covered.view()->identity == 3);
    covered.reset();
    assert(dead_views == 4 && dead_mounts == 5 && dead_nodes == 5 && dead_entries == 20005);
    mount = new Mount{};
    mount->destroy = destroy;
    node = inode(mount);
    root = child(node, {});
    for (unsigned i = 0; i < 20000; ++i) {
        auto* attachment = view(root, covered, i + 5);
        covered = Path(*attachment, root.get());
        release(attachment);
    }
    root.reset();
    release(node);
    release(mount);
    covered.reset();
    assert(dead_views == 20004 && dead_mounts == 6 && dead_nodes == 6 && dead_entries == 20006);
    std::puts(
        "PASS: owning VFS paths/views, concurrent pins, distinct attachments and exact reclamation");
}
