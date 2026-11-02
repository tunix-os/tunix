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

struct Backing {
    Mount mount{};
    Node inode{};
    Dentry root{};
    Dentry children[MountTopology::capacity]{};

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
        MountView* retired = nullptr;
        assert(left.remove(*a, retired) == -TU_EBUSY && !retired);
        remove(left, *x);
        assert(left.parent(old).same_location(old) && left.cross(cover).same_location(cover));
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
        MountView* views[MountTopology::capacity]{};
        for (unsigned i = 0; i < MountTopology::capacity; ++i) {
            views[i] = view(mounted, Path(*root, &backing.children[i]), 101 + i);
            auto revision = table.revision();
            const auto error = table.insert(*views[i]);
            if (i + 1 == MountTopology::capacity) {
                assert(error == -TU_ENOSPC && table.revision() == revision);
                assert(!views[i]->published_once && !backing.children[i].mount_views);
            } else {
                assert(!error && table.revision() == revision + 1);
            }
        }
        // All indexed collisions must preserve exact attachment+dentry identity.
        for (unsigned i = 0; i + 1 < MountTopology::capacity; ++i)
            assert(table.cross(Path(*root, &backing.children[i])).view() == views[i]);
        for (unsigned i = 0; i + 1 < MountTopology::capacity; ++i)
            remove(table, *views[i]);
        for (auto* entry : views)
            release(entry);
        remove(table, *root);
        release(root);
    }
    assert(dead_views == 70);
    puts("PASS: attachment index, independent views, detach lifetime and capacity rollback");
}
