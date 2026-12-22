// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/vfs_topology.hpp>
#include <kernel/debug.hpp>
#include <cassert>
#include <cstdio>
#include <cstdlib>

namespace kernel::debug {
[[noreturn]] void panic(const char*, const char*) {
    std::abort();
}
}

using namespace kernel::vfs;

namespace {
unsigned dead_views;
constexpr unsigned population = 160;

struct Backing {
    Mount mount{};
    Node inode{};
    Dentry root{};
    Dentry children[population]{};

    Backing() {
        inode.mount = &mount;
        inode.mode = TU_S_IFDIR | 0755;
        root.node = &inode;
        root.parent = &root;
        root.name = "/";
        mount.root = &root;
        for (auto& child : children) {
            child.parent = &root;
            child.node = &inode;
            child.name = "slot";
        }
    }

    ~Backing() {
        assert(root.references == 1);
        for (const auto& child : children)
            assert(child.references == 1 && !child.mount_views);
    }
};

MountView* view(Backing& backing, const Path& covered, uint64_t identity) {
    auto* result = new MountView{};
    result->backing = &backing.mount;
    result->root = &backing.root;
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

void remove(MountTopology& table, MountView& view) {
    MountView* retired = nullptr;
    assert(!table.remove(view, retired) && retired == &view);
    release(retired);
}
}

int main() {
    Backing backing, mounted;
    {
        MountTopology left, right;
        auto* a = view(backing, {}, 1);
        auto* b = view(backing, {}, 2);
        assert(!left.insert(*a) && !right.insert(*b));
        assert(!left.root().same_location(right.root()));
        Path cover(*a, &backing.children[0]), other_cover(*b, &backing.children[0]);
        auto* x = view(mounted, cover, 3);
        auto* y = view(mounted, other_cover, 4);
        assert(!left.insert(*x) && !right.insert(*y));
        assert(backing.children[0].mount_views == 2 && mountpoint(backing.children[0]));
        Path old = left.cross(cover);
        assert(old.view() == x && right.cross(other_cover).view() == y);
        assert(right.cross(cover).same_location(cover));
        assert(left.parent(old).same_location(left.root()));
        assert(right.parent(old).same_location(old));
        assert(left.beneath(left.root(), old));
        assert(!right.beneath(right.root(), old));
        assert(!left.beneath(cover, old));
        Dentry disconnected{};
        disconnected.node = &mounted.inode;
        assert(!left.beneath(left.root(), Path(*x, &disconnected)));
        MountView* retired = nullptr;
        assert(left.remove(*a, retired) == -TU_EBUSY && !retired);
        remove(left, *x);
        assert(left.parent(old).same_location(old) && left.cross(cover).same_location(cover));
        assert(!left.beneath(left.root(), old));
        assert(left.insert(*x) == -TU_EBUSY); // No stale-view resurrection.
        assert(mountpoint(backing.children[0]) && backing.children[0].mount_views == 1);
        auto* replacement = view(mounted, cover, 5);
        assert(!left.insert(*replacement));
        assert(left.cross(cover).view() == replacement && left.parent(old).same_location(old));
        remove(left, *replacement);
        remove(right, *y);
        assert(!mountpoint(backing.children[0]));
        release(replacement);
        release(x);
        release(y);
        remove(left, *a);
        remove(right, *b);
        release(a);
        release(b);
    }
    assert(dead_views == 5);
    {
        MountTopology table;
        auto* root = view(backing, {}, 100);
        assert(!table.insert(*root));
        MountView* views[population]{};
        for (unsigned i = 0; i < population; ++i) {
            views[i] = view(mounted, Path(*root, &backing.children[i]), 101 + i);
            const auto revision = table.revision();
            assert(!table.insert(*views[i]) && table.revision() == revision + 1);
        }
        assert(table.size() == population + 1);
        for (unsigned i = 0; i < population; ++i)
            assert(table.cross(Path(*root, &backing.children[i])).view() == views[i]);
        assert(table.backing_at_least(uintptr_t(&mounted.mount)) == &mounted.mount);
        for (unsigned i = 0; i < population; ++i)
            remove(table, *views[i]);
        for (auto* entry : views)
            release(entry);
        remove(table, *root);
        release(root);
    }
    assert(dead_views == 6 + population);
    {
        MountTopology table;
        auto* root = view(backing, {}, 200);
        auto* temporary = view(mounted, Path(*root, &backing.children[0]), 201);
        auto* parent = view(mounted, Path(*root, &backing.children[1]), 202);
        assert(!table.insert(*root) && !table.insert(*temporary) && !table.insert(*parent));
        remove(table, *temporary);
        release(temporary);
        auto* child = view(backing, Path(*parent, &mounted.children[0]), 203);
        assert(!table.insert(*child));
        assert(table.first() == root && root->published_next == parent &&
               parent->published_next == child && !child->published_next);
        Path held(*child, child->root);
        auto* retired = table.drain();
        assert(!table.size() && !table.root());
        assert(!root->publication && !parent->publication && !child->publication);
        assert(!mountpoint(backing.children[1]) && !mountpoint(mounted.children[0]));
        while (retired) {
            auto* current = retired;
            retired = current->retirement_next;
            release(current);
        }
        release(root);
        release(parent);
        release(child);
        assert(held.view()->covered.view() == parent);
    }
    assert(dead_views == 10 + population);
    {
        constexpr unsigned depth = TU_PATH_MAX + 32;
        auto* directories = new Dentry[depth]{};
        MountTopology table;
        auto* root = view(backing, {}, 300);
        assert(!table.insert(*root));
        auto* parent = &backing.root;
        for (unsigned i = 0; i < depth; ++i) {
            directories[i].parent = parent;
            directories[i].node = &backing.inode;
            parent = &directories[i];
        }
        Path leaf(*root, parent);
        assert(table.beneath(table.root(), leaf));
        assert(!table.beneath(leaf, table.root()));
        remove(table, *root);
        assert(!table.beneath(Path(*root, root->root), leaf));
        release(root);
        // The retained leaf must drop its pin before freeing the fixture tree.
        for (unsigned i = 0; i < depth; ++i)
            assert(directories[i].references == (i + 1 == depth ? 2u : 1u));
        leaf.reset();
        delete[] directories;
    }
    assert(dead_views == 11 + population);
    puts("PASS: attachment growth, independent views, detach lifetime and deep ancestry");
}
