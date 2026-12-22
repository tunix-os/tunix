// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/mount_namespace.hpp>
#include <kernel/heap.hpp>
#include <kernel/debug.hpp>
#include <kernel/console.hpp>
#include <kernel/smp.hpp>
#include <new>

#if TUNIX_SELF_TESTS
namespace kernel::vfs {
void mount_view_test_budget(size_t);

namespace {
void require(bool okay, unsigned line = __builtin_LINE()) {
    if (!okay) {
        KLOG(error, "mount-namespace-test", "line=%u", uint64_t(line));
        debug::panic("mount-namespace-test", "ownership/clone regression");
    }
}

Path directory_at(const Path& root, const Path& parent, const char* name, uint64_t number) {
    auto* inode = namespace_inode(root, number, TU_S_IFDIR | 0755, nullptr);
    require(inode);
    Path result;
    require(!namespace_link(parent, name, *inode, &result));
    release(inode);
    return result;
}

bool equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

struct ClonePause {
    MountNamespace* source;
    thread::Completion prepared{}, resume{};
};

ClonePause* clone_pause;

void clone_race_test() {
    auto a = namespace_root(87), b = namespace_root(88);
    auto slot = directory_at(a, a, "slot", 2);
    MountNamespace* source = nullptr;
    require(!create_mount_namespace(a, source));

    struct Worker {
        MountNamespace* source;
        Path root;
        MountNamespace* result = nullptr;
        Path new_root{}, new_cwd{};
        long error = 0;
    } worker{source, namespace_root(*source)};

    ClonePause pause{source};
    __atomic_store_n(&clone_pause, &pause, __ATOMIC_RELEASE);
    auto* task = thread::create(
        [](void* argument) {
            auto& state = *static_cast<Worker*>(argument);
            state.error = clone_mount_namespace(*state.source, state.root, state.root, state.result,
                                                state.new_root, state.new_cwd);
        },
        &worker, {smp::online_count() > 1 ? 1u : 0u});
    require(task && pause.prepared.wait() == thread::WaitResult::ready);
    Path cover, attached;
    require(!namespace_resolve(*source, worker.root, "slot", cover));
    require(!namespace_attach(*source, cover, b, attached));
    pause.resume.signal();
    require(thread::join(*task) == thread::WaitResult::ready && thread::reap(*task));
    __atomic_store_n(&clone_pause, static_cast<ClonePause*>(nullptr), __ATOMIC_RELEASE);
    require(worker.error == -TU_EAGAIN && !worker.result && !worker.new_root && !worker.new_cwd);
    require(mount_namespace_usage().namespaces == 1 && mount_namespace_usage().views == 2);
    require(!namespace_detach(*source, attached));
    release(source);
    require(!namespace_unlink(a, "slot", true));
}

void clone_test() {
    auto a = namespace_root(81), b = namespace_root(82), c = namespace_root(83);
    auto slot = directory_at(a, a, "slot", 2);
    auto inside = directory_at(b, b, "inside", 2);
    auto leaf = directory_at(c, c, "leaf", 2);
    MountNamespace* source = nullptr;
    require(!create_mount_namespace(a, source));
    auto root = namespace_root(*source);
    Path cover, attachment, nested, cwd;
    require(!namespace_resolve(*source, root, "slot", cover));
    require(!namespace_attach(*source, cover, b, attachment));
    require(!namespace_resolve(*source, root, "slot/inside", cover));
    require(!namespace_attach(*source, cover, c, nested));
    require(!namespace_resolve(*source, root, "slot/inside/leaf", cwd));
    MountNamespace* copy = nullptr;
    Path new_root, new_cwd;
    require(!clone_mount_namespace(*source, root, cwd, copy, new_root, new_cwd));
    require(namespace_identity(*source) != namespace_identity(*copy));
    require(new_root.get() == root.get() && new_root.view() != root.view());
    require(new_cwd.get() == cwd.get() && new_cwd.view() != cwd.view());
    require(new_cwd.view()->identity != cwd.view()->identity);
    char text[128];
    require(namespace_path(*copy, new_cwd, text, sizeof(text)) > 0 &&
            equal(text, "/slot/inside/leaf"));
    Path found;
    require(!namespace_resolve(*copy, new_cwd, "../../..", found) && found.same_location(new_root));
    // Content/metadata are shared; only attachment topology is copied.
    auto shared = directory_at(c, c, "shared", 3);
    require(!namespace_resolve(*source, root, "slot/inside/shared", found) &&
            found.get() == shared.get());
    require(!namespace_resolve(*copy, new_root, "slot/inside/shared", found) &&
            found.get() == shared.get());
    require(namespace_detach(*source, attachment) == -TU_EBUSY);
    require(!namespace_detach(*source, nested) && !namespace_detach(*source, attachment));
    require(namespace_resolve(*source, root, "slot/inside", found) == -TU_ENOENT);
    require(!namespace_resolve(*copy, new_root, "slot/inside/leaf", found) &&
            found.get() == leaf.get());
    require(namespace_unlink(a, "slot", true) == -TU_EBUSY);
    MountNamespace* failed = nullptr;
    Path failed_root, failed_cwd;
    const auto usage = mount_namespace_usage();
    require(clone_mount_namespace(*source, root, cwd, failed, failed_root, failed_cwd) ==
            -TU_EXDEV);
    require(!failed && !failed_root && !failed_cwd && mount_namespace_usage().views == usage.views);
    retain(*source);
    release(source); // Extra pin does not retire the live topology.
    require(namespace_root(*source).same_location(root));
    release(source);
    release(copy); // Retained Paths outlive both namespace objects.
    require(mount_namespace_usage().namespaces == 0 && mount_namespace_usage().views > 0);
    require(!root.view()->publication && !new_cwd.view()->publication);
    require(!namespace_unlink(a, "slot", true));
    require(!namespace_unlink(b, "inside", true));
    require(!namespace_unlink(c, "leaf", true));
    require(!namespace_unlink(c, "shared", true));
}

void subtree_test() {
    auto a = namespace_root(91), b = namespace_root(92), c = namespace_root(93);
    auto scope = directory_at(a, a, "scope", 2);
    auto nested = directory_at(a, scope, "nested", 3);
    directory_at(a, nested, "volume", 4);
    directory_at(a, a, "outside", 5);
    directory_at(b, b, "leaf", 2);
    MountNamespace *source = nullptr, *copy = nullptr;
    require(!create_mount_namespace(a, source, mount_nosuid));
    auto root = namespace_root(*source);
    Path base, hidden, cover, outer, attached;
    require(!namespace_resolve(*source, root, "scope", base));
    require(!namespace_resolve(*source, root, "outside", hidden));
    require(!namespace_attach(*source, hidden, c, outer));
    require(!namespace_resolve(*source, root, "scope/nested/volume", cover));
    require(!namespace_attach(*source, cover, b, attached, mount_readonly));

    Path worker, cwd, point, leaf, found;
    auto clone = [&](const Path& directory) {
        return clone_mount_namespace(*source, directory, directory, copy, worker, cwd, 0,
                                     MountClone::subtree);
    };
    require(clone(hidden) == -TU_EXDEV && !copy && !worker && !cwd);
    require(!clone(base) && worker.same_location(cwd));
    require(mount_namespace_usage().views == 5);
    require(!namespace_resolve(*copy, cwd, "../../..", found) && found.same_location(worker));
    require(namespace_resolve(*copy, cwd, "/outside", found) == -TU_ENOENT);
    require(!namespace_resolve(*copy, cwd, "nested", point));
    require(!namespace_resolve(*copy, cwd, "/nested/volume/leaf", leaf));
    require((mount_restrictions(leaf) & (mount_nosuid | mount_readonly)) ==
            (mount_nosuid | mount_readonly));
    require(!namespace_resolve(*copy, leaf, "../../..", found) && found.same_location(worker));

    // A sibling namespace can move a whole branch containing a mount.
    // Neither a saved directory nor an attached child may ascend out of /.
    char name[64];
    require(!namespace_rename(scope, "nested", a, "moved"));
    require(namespace_resolve(*copy, point, "../outside", found) == -TU_EXDEV);
    require(namespace_resolve(*copy, leaf, "..", found) == -TU_EXDEV);
    require(namespace_path(*copy, leaf, name, sizeof(name)) == -TU_ENOENT);
    require(!namespace_resolve(*copy, point, "/", found) && found.same_location(worker));
    require(!namespace_rename(a, "moved", scope, "new"));
    require(namespace_path(*copy, leaf, name, sizeof(name)) > 0 && equal(name, "/new/volume/leaf"));
    release(copy);
    release(source);
    require(!namespace_unlink(b, "leaf", true));
    require(!namespace_unlink(nested, "volume", true));
    require(!namespace_unlink(scope, "new", true));
    require(!namespace_unlink(a, "scope", true));
    require(!namespace_unlink(a, "outside", true));
}

void policy_test() {
    MountNamespace* restricted = nullptr;
    require(!create_mount_namespace(vfs::root(), restricted, mount_noexec | mount_nosuid));
    auto root = namespace_root(*restricted);
    // Embedded poweroff points to /bin/shutdown. In a /bin-rooted worker
    // that absolute target is absent even though /shutdown is present.
    Path bin, rooted, cwd, target;
    MountNamespace* inside = nullptr;
    require(!namespace_resolve(*restricted, root, "/bin", bin));
    require(!namespace_resolve(*restricted, bin, "poweroff", target));
    require(
        !clone_mount_namespace(*restricted, bin, bin, inside, rooted, cwd, 0, MountClone::subtree));
    require(namespace_resolve(*inside, cwd, "poweroff", target) == -TU_ENOENT);
    require(!namespace_resolve(*inside, cwd, "/shutdown", target));
    require(mount_restrictions(target) & mount_noexec);
    release(inside);

    auto* files = create_files();
    require(files);
    Image executable;
    require(image(root, "/bin/child", executable, nullptr, false, restricted) == -TU_EACCES);
    require(open(*files, root, "/bin/child", TU_O_RDONLY | TU_O_IMAGE, nullptr, false, 0666, 0022,
                 false, restricted) == -TU_EACCES);
    const auto readable = open(*files, root, "/bin/child", TU_O_RDONLY, nullptr, false, 0666, 0022,
                               false, restricted);
    require(readable >= 0 && !close(*files, int(readable)));
    MountNamespace* copy = nullptr;
    Path copy_root, copy_cwd;
    require(!clone_mount_namespace(*restricted, root, root, copy, copy_root, copy_cwd));
    require((copy_root.view()->restrictions & (mount_noexec | mount_nosuid)) ==
            (mount_noexec | mount_nosuid));
    require(image(copy_root, "/bin/child", executable, nullptr, false, copy) == -TU_EACCES);
    release(copy);
    release(restricted);
    Path dev;
    require(!resolve(vfs::root(), "/dev", dev));
    restricted = nullptr;
    require(!create_mount_namespace(dev, restricted, mount_nodev));
    auto dev_root = namespace_root(*restricted);
    require(open(*files, dev_root, "/null", TU_O_WRONLY, nullptr, false, 0666, 0022, false,
                 restricted) == -TU_EACCES);
    release(restricted);
    restricted = nullptr;
    require(!create_mount_namespace(dev, restricted));
    dev_root = namespace_root(*restricted);
    const auto writable =
        open(*files, dev_root, "/null", TU_O_WRONLY, nullptr, false, 0666, 0022, false, restricted);
    require(writable >= 0 && !close(*files, int(writable)));
    release(restricted);
    release(files);
}

void namespace_growth_test() {
    auto backing = namespace_root(84);
    constexpr unsigned population = 96;
    MountNamespace* spaces[population]{};
    for (auto& space : spaces)
        require(!create_mount_namespace(backing, space));
    MountNamespace* excess = nullptr;
    auto retained = namespace_root(*spaces[0]);
    const auto old_id = namespace_identity(*spaces[0]);
    release(spaces[0]);
    spaces[0] = nullptr;
    require(!create_mount_namespace(backing, excess) && namespace_identity(*excess) > old_id);
    require(mount_namespace_usage().namespaces == population &&
            mount_namespace_usage().views == population + 1);
    for (auto* space : spaces)
        release(space);
    release(excess);
    require(mount_namespace_usage().namespaces == 0 && mount_namespace_usage().views == 1);
}

void retained_growth_test() {
    auto a = namespace_root(85), b = namespace_root(86);
    auto slot = directory_at(a, a, "slot", 2);
    auto temporary = directory_at(a, a, "temporary", 3);
    MountNamespace* source = nullptr;
    require(!create_mount_namespace(a, source));
    auto root = namespace_root(*source);
    Path cover, active;
    require(!namespace_resolve(*source, root, "slot", cover));
    require(!namespace_attach(*source, cover, b, active));
    require(!namespace_resolve(*source, root, "temporary", cover));
    constexpr unsigned retained = 2100;
    auto* paths = static_cast<Path*>(memory::allocate(sizeof(Path) * retained, alignof(Path)));
    require(paths);
    for (unsigned i = 0; i < retained; ++i)
        new (&paths[i]) Path{};
    for (unsigned i = 0; i < retained; ++i) {
        require(!namespace_attach(*source, cover, b, paths[i]));
        require(!namespace_detach(*source, paths[i]));
    }
    require(mount_namespace_usage().views == retained + 2);
    // Two-view clone has room to stage its first view only. OOM must drop that
    // staged graph and namespace without changing source or publishing outputs.
    MountNamespace* failed = nullptr;
    Path failed_root, failed_cwd;
    mount_view_test_budget(1);
    const auto error =
        clone_mount_namespace(*source, root, active, failed, failed_root, failed_cwd);
    mount_view_test_budget(SIZE_MAX);
    require(error == -TU_ENOMEM);
    require(!failed && !failed_root && !failed_cwd);
    require(mount_namespace_usage().namespaces == 1 &&
            mount_namespace_usage().views == retained + 2);
    for (unsigned i = 0; i < retained; ++i)
        paths[i].~Path();
    memory::deallocate(paths);
    require(mount_namespace_usage().views == 2);
    release(source);
    require(!namespace_unlink(a, "slot", true));
    require(!namespace_unlink(a, "temporary", true));
}
}

void mount_namespace_clone_checkpoint(MountNamespace& source) {
    auto* pause = __atomic_load_n(&clone_pause, __ATOMIC_ACQUIRE);
    if (!pause || pause->source != &source)
        return;
    pause->prepared.signal();
    require(pause->resume.wait() == thread::WaitResult::ready);
}

void mount_namespace_test() {
    const auto before = namespace_statistics();
    require(!mount_namespace_usage().namespaces && !mount_namespace_usage().views);
    clone_test();
    require(!mount_namespace_usage().namespaces && !mount_namespace_usage().views);
    subtree_test();
    require(!mount_namespace_usage().namespaces && !mount_namespace_usage().views);
    clone_race_test();
    require(!mount_namespace_usage().namespaces && !mount_namespace_usage().views);
    policy_test();
    require(!mount_namespace_usage().namespaces && !mount_namespace_usage().views);
    namespace_growth_test();
    require(!mount_namespace_usage().namespaces && !mount_namespace_usage().views);
    retained_growth_test();
    require(!mount_namespace_usage().namespaces && !mount_namespace_usage().views);
    const auto after = namespace_statistics();
    require(before.mounts == after.mounts && before.inodes == after.inodes &&
            before.dentries == after.dentries);
    console::write("vfs: namespace cloning, identity remap, retained growth and rollback passed\n");
}
}
#endif
