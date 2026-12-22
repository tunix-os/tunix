// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/vfs_namespace.hpp>
#include <kernel/mount_namespace.hpp>
#include <kernel/debug.hpp>
#include <kernel/console.hpp>
#include <kernel/smp.hpp>

#if TUNIX_SELF_TESTS
namespace kernel::vfs {
namespace {
void require(bool okay, unsigned line = __builtin_LINE()) {
    if (!okay) {
        KLOG(error, "namespace-test", "line=%u", uint64_t(line));
        debug::panic("namespace-test", "mutation/lifetime regression");
    }
}

constexpr Operations contents{
    [](File& file, Transfer& transfer, size_t bytes) -> long {
        return !bytes ? 0 : transfer.out(transfer.context, 0, file.node->data, 1) ? 1 : -TU_EFAULT;
    },
    nullptr, nullptr, nullptr};

struct DeferredOpen {
    unsigned prepared = 0, released = 0;
    bool fail = false;
};

constexpr Operations deferred_contents = [] {
    Operations operations = contents;
    operations.open = [](File& file, unsigned) -> long {
        file.context = const_cast<uint8_t*>(file.node->data);
        return 0;
    };
    operations.open_unlocked = [](File& file, unsigned,
                                  const security::Credentials& credentials) -> long {
        auto& state = *static_cast<DeferredOpen*>(file.context);
        // Taking the writer here would deadlock if open retained its topology
        // read lease. Admission pins the object, not a namespace-wide lock.
        {
            NamespaceWrite topology;
            ++state.prepared;
        }
        thread::yield();
        return state.fail ? -TU_EINTR : credentials.user.effective == 123 ? 0 : -TU_EACCES;
    };
    operations.release = [](File& file) {
        if (file.context)
            ++static_cast<DeferredOpen*>(file.context)->released;
    };
    return operations;
}();

const uint8_t a_data = 'a', b_data = 'b';

Path make_directory(const Path& root, const Path& parent, const char* name, uint64_t inode) {
    auto* node = namespace_inode(root, inode, TU_S_IFDIR | 0755, nullptr);
    require(node);
    Path result;
    require(!namespace_link(parent, name, *node, &result));
    release(node);
    return result;
}

bool equal(const char* a, const char* b) {
    while (*a && *a == *b) {
        ++a;
        ++b;
    }
    return *a == *b;
}

// Stack fixture owns the initial view pin; table pins and all returned Paths
// must be gone before it releases that owner. The production release routine
// still drops the real dentry/backing and covered-path references.
struct ScopedView {
    MountView view;

    ScopedView(const Path& root, const Path& covered, uint64_t identity) {
        view.backing = root->node->mount;
        view.root = root.get();
        retain(*view.root);
        __atomic_add_fetch(&view.backing->retained_views, 1u, __ATOMIC_RELEASE);
        view.covered = covered;
        view.identity = identity;
        view.destroy = [](MountView*) {};
    }

    ~ScopedView() {
        require(view.references == 1);
        release(&view);
    }
};

void publish(MountTopology& table, MountView& view) {
    NamespaceWrite topology;
    require(!table.insert(view));
}

void detach(MountTopology& table, MountView& view) {
    MountView* retired = nullptr;
    {
        NamespaceWrite topology;
        require(!table.remove(view, retired));
    }
    release(retired);
}

void scoped_topology_test() {
    auto a = namespace_root(75), b = namespace_root(76), c = namespace_root(77);
    require(a && b && c);
    auto slot = make_directory(a, a, "slot", 2);
    auto inside = make_directory(b, b, "inside", 2);
    auto leaf = make_directory(c, c, "leaf", 2);
    ScopedView first(a, {}, 1), second(a, {}, 2);
    ScopedView mounted(b, Path(first.view, slot.get()), 3);
    ScopedView nested(c, Path(mounted.view, inside.get()), 4);
    ScopedView replacement(b, Path(first.view, slot.get()), 5);
    MountTopology left, right;
    publish(left, first.view);
    publish(right, second.view);
    publish(left, mounted.view);
    publish(left, nested.view);
    auto base = left.root(), other = right.root();
    Path result, held;
    require(!resolve_scoped(left, base, "/slot/inside/leaf", held));
    require(held.get() == leaf.get() && held.view() == &nested.view);
    require(!resolve_scoped(right, other, "/slot", result));
    require(result.get() == slot.get() && result.view() == &second.view);
    require(resolve_scoped(right, other, "/slot/inside", result) == -TU_ENOENT);
    require(!resolve_scoped(left, held, "../../..", result) && result.same_location(base));
    require(!resolve_scoped(left, base, "/../../", result) && result.same_location(base));
    require(resolve_scoped(left, base, "..", result, nullptr, true) == -TU_EPERM);
    require(resolve_scoped(left, base, "/slot", result, nullptr, true) == -TU_EPERM);
    char name[128];
    require(path(held, name, sizeof(name)) == -TU_ENOTSUP);
    require(path_scoped(left, held, name, sizeof(name)) > 0 && equal(name, "/slot/inside/leaf"));
    require(path_scoped(right, held, name, sizeof(name)) == -TU_ENOENT);
    // A transferred directory descriptor retains access through its original
    // live mount tree; an absolute path still starts in the receiving view.
    require(!resolve_scoped(right, held, "../../..", result) && result.same_location(base));
    require(!resolve_scoped(right, held, "/", result) && result.same_location(other));
    require(path_scoped(left, held, name, 2) == -TU_ERANGE);
    {
        NamespaceRead topology;
        Path missing;
        char leaf_name[TU_NAME_MAX + 1];
        require(resolve_scoped_locked(left, base, "/slot/inside/absent", result, nullptr, false,
                                      true, &missing, leaf_name) == -TU_ENOENT);
        require(missing.view() == &nested.view && missing.get() == c.get() &&
                equal(leaf_name, "absent"));
    }
    // Covers in another view still protect shared dentries from mutation.
    require(namespace_unlink(a, "slot", true) == -TU_EBUSY);
    require(namespace_rename(a, "slot", a, "moved") == -TU_EBUSY);
    MountView* retired = nullptr;
    {
        NamespaceWrite topology;
        require(left.remove(mounted.view, retired) == -TU_EBUSY && !retired);
    }
    detach(left, nested.view);
    require(path_scoped(left, held, name, sizeof(name)) == -TU_ENOENT);
    require(!resolve_scoped(left, held, "..", result) && result.get() == c.get());
    require(!resolve_scoped(left, result, "..", result) && result.get() == c.get());
    detach(left, mounted.view);
    publish(left, replacement.view);
    require(!resolve_scoped(left, base, "/slot/inside", result) &&
            result.view() == &replacement.view && result.get() == inside.get());
    require(path_scoped(left, held, name, sizeof(name)) == -TU_ENOENT);
    require(resolve(base, "/dev", result) == -TU_ENOTSUP);
    {
        // Use the real boot filesystem, whose dev dentry has a legacy cover.
        // An explicit view without that attachment must see the covered dir.
        ScopedView boot(vfs::root(), {}, 6);
        MountTopology isolated;
        publish(isolated, boot.view);
        Path legacy_dev, scoped_dev;
        require(!resolve(vfs::root(), "/dev", legacy_dev));
        require(!resolve_scoped(isolated, isolated.root(), "/dev", scoped_dev));
        require(scoped_dev.get() != legacy_dev.get() && scoped_dev.view() == &boot.view);
        require(resolve_scoped(isolated, isolated.root(), "/dev/null", scoped_dev) == -TU_ENOENT);
        detach(isolated, boot.view);
    }
    detach(left, replacement.view);
    detach(left, first.view);
    detach(right, second.view);
    require(!namespace_unlink(a, "slot", true));
    require(!namespace_unlink(b, "inside", true));
    require(!namespace_unlink(c, "leaf", true));
    console::write("vfs: scoped attachment traversal, independent views and detach passed\n");
}

void wide_directory_test() {
    constexpr unsigned children = 5000;
    auto root = namespace_root(78);
    require(bool(root));
    auto wide = make_directory(root, root, "wide", 2);
    auto* inode = namespace_inode(root, 3, TU_S_IFREG | 0444, &contents, &a_data, 1);
    require(inode);
    const auto name_for = [](unsigned index, char (&name)[5]) {
        for (unsigned i = 4; i; --i) {
            name[i - 1] = char('0' + index % 10);
            index /= 10;
        }
        name[4] = 0;
    };
    char name[5];
    for (unsigned i = 0; i < children; ++i) {
        name_for(i, name);
        require(!namespace_link(wide, name, *inode));
    }
    require(!namespace_unlink(wide, "0000"));
    require(!namespace_link(root, "staging", *inode));
    require(!namespace_rename(root, "staging", wide, "moved"));
    File file{};
    file.entry = wide;
    auto enumerate = wide->node->mount->filesystem->entry;
    tunix_dirent item{};
    int64_t cookie = 2;
    for (unsigned i = 1; i < children; ++i) {
        name_for(i, name);
        require(enumerate(file, cookie, item) == 1 && equal(item.d_name, name) &&
                item.d_off > cookie);
        cookie = item.d_off;
    }
    require(enumerate(file, cookie, item) == 1 && equal(item.d_name, "moved"));
    require(enumerate(file, item.d_off, item) == 0);
    for (unsigned i = 1; i < children; ++i) {
        name_for(i, name);
        Path found;
        require(!resolve(wide, name, found) && found->node == inode);
        require(!namespace_unlink(wide, name));
    }
    require(!namespace_unlink(wide, "moved"));
    require(!namespace_unlink(root, "wide", true));
    release(inode);
    console::write(
        "vfs: indexed 5000 managed directory entries and resumed across a removed cookie\n");
}
}

void namespace_lock_test();

void namespace_mutation_test() {
    namespace_lock_test();
    const auto before = namespace_statistics();
    wide_directory_test();
    scoped_topology_test();
    mount_namespace_test();
    mount_propagation_test();
    {
        auto root = namespace_root(71);
        auto other = namespace_root(72);
        require(root && other);
        Path cover;
        require(!resolve(vfs::root(), "/lib", cover));
        MountBinding binding;
        require(!binding.attach(cover, root));
        auto a = make_directory(root, root, "a", 2);
        auto b = make_directory(root, root, "b", 3);
        auto child = make_directory(root, a, "child", 4);
        MountView view{};
        view.backing = root->node->mount;
        view.root = root.get();
        retain(*view.root);
        __atomic_add_fetch(&view.backing->retained_views, 1u, __ATOMIC_RELEASE);
        view.destroy = [](MountView*) {}; // Stack-owned fixture; release still drops its root.
        {
            Path scoped(view, root.get()), rejected;
            require(resolve(scoped, ".", rejected) == -TU_ENOTSUP);
            MountBinding rejected_binding;
            require(rejected_binding.attach(cover, scoped) == -TU_ENOTSUP);
        }
        release(&view);

        char visible[TU_PATH_MAX];
        require(path(child, visible, sizeof(visible)) > 0 && equal(visible, "/lib/a/child"));
        auto* node = namespace_inode(root, 5, TU_S_IFREG | 0444, &contents, &a_data, 1);
        auto* target = namespace_inode(root, 6, TU_S_IFREG | 0444, &contents, &b_data, 1);
        require(node && target);
        require(!namespace_inode(root, 7, 0120000 | 0777, &contents)); // No symlink admission yet.
        auto revision = namespace_revision(a);
        require(!namespace_link(a, "file", *node));
        require(!namespace_current(a, revision));
        require(namespace_link(a, "stale", *node, nullptr, revision) == -TU_EAGAIN);
        require(!namespace_link(b, "alias", *node));
        require(!namespace_link(b, "target", *target));
        tunix_stat metadata;
        stat(*node, metadata);
        require(metadata.st_nlink == 2);
        auto* files = create_files();
        require(files);
        DeferredOpen deferred;
        auto* deferred_node = namespace_inode(root, 8, TU_S_IFREG | 0444, &deferred_contents,
                                              reinterpret_cast<const uint8_t*>(&deferred));
        require(deferred_node && !namespace_link(a, "deferred", *deferred_node));
        security::Credentials opener;
        opener.user.effective = 123;
        deferred.fail = true;
        for (unsigned attempt = 0; attempt < TU_OPEN_MAX + 1; ++attempt)
            require(open(*files, a, "deferred", TU_O_RDONLY, &opener) == -TU_EINTR);
        require(deferred.prepared == TU_OPEN_MAX + 1 && deferred.released == deferred.prepared);
        deferred.fail = false;
        const auto prepared_fd = open(*files, a, "deferred", TU_O_RDONLY, &opener);
        require(prepared_fd == 0); // Failed preparations returned the reserved slot.
        require(!namespace_unlink(a, "deferred"));
        release(deferred_node);
        require(!close(*files, prepared_fd) && deferred.released == deferred.prepared);
        const auto old_fd = open(*files, b, "target", TU_O_RDONLY);
        const auto file_fd = open(*files, a, "file", TU_O_RDONLY);
        require(old_fd >= 0 && file_fd >= 0);
        require(namespace_rename(root, "a", child, "cycle") == -TU_EINVAL);
        require(namespace_rename(root, "a", other, "cross") == -TU_EXDEV);
        require(namespace_rename(root, "a", root, "b") == -TU_ENOTEMPTY);
        require(namespace_rename(a, "file", root, "b") == -TU_EISDIR);
        require(namespace_unlink(root, "a", true) == -TU_ENOTEMPTY);
        require(namespace_unlink(root, "a") == -TU_EISDIR);
        require(namespace_unlink(a, "file", true) == -TU_ENOTDIR);
        require(!namespace_rename(a, "file", b, "target"));
        stat(*target, metadata);
        require(metadata.st_nlink == 0);
        File* held;
        require(!get(*files, old_fd, TU_RIGHT_READ, held));
        uint8_t byte = 0;
        Transfer transfer{&byte,
                          [](void* p, size_t, const void* data, size_t n) {
                              *static_cast<uint8_t*>(p) = *static_cast<const uint8_t*>(data);
                              return n == 1;
                          },
                          nullptr};
        require(read(*held, transfer, 1) == 1 && byte == 'b');
        put(held);
        require(!namespace_unlink(b, "target"));
        require(!namespace_unlink(b, "alias"));
        stat(*node, metadata);
        require(metadata.st_nlink == 0);
        require(!get(*files, file_fd, TU_RIGHT_READ, held));
        require(!close(*files, file_fd));
        require(read(*held, transfer, 1) == 1 && byte == 'a');
        put(held);
        require(!close(*files, old_fd));

        // Directory snapshots survive rename during checked copyout. The copy
        // hook can take the topology writer because entries() released its read lease.
        require(!namespace_link(a, "snapshot", *node));
        const auto dir_fd = open(*files, a, ".", TU_O_RDONLY | TU_O_DIRECTORY);
        require(dir_fd >= 0 && !get(*files, dir_fd, TU_RIGHT_READDIR, held));

        struct Snapshot {
            Path directory;
            tunix_dirent record{};
            bool renamed = false;
        } snapshot{a};

        Transfer record{&snapshot,
                        [](void* p, size_t, const void* data, size_t n) {
                            auto& state = *static_cast<Snapshot*>(p);
                            require(n == sizeof(tunix_dirent));
                            state.record = *static_cast<const tunix_dirent*>(data);
                            if (equal(state.record.d_name, "snapshot")) {
                                require(!namespace_rename(state.directory, "snapshot",
                                                          state.directory, "renamed"));
                                state.renamed = true;
                            }
                            return true;
                        },
                        nullptr};
        for (unsigned i = 0; i < 4 && !snapshot.renamed; ++i)
            require(entries(*held, record, sizeof(tunix_dirent)) == sizeof(tunix_dirent));
        require(snapshot.renamed && equal(snapshot.record.d_name, "snapshot"));
        require(!seek(*held, 0, TU_SEEK_SET));
        Transfer fail{nullptr, [](void*, size_t, const void*, size_t) { return false; }, nullptr};
        require(entries(*held, fail, sizeof(tunix_dirent)) == -TU_EFAULT && held->position == 0);
        put(held);
        require(!close(*files, dir_fd));
        require(!namespace_unlink(a, "renamed"));

        struct Race {
            Path root, directory;
            Files* files;
            bool failed = false;
            unsigned successes = 0;
            thread::Completion observed{};
        } race{root, a, files};

        require(!namespace_link(a, "race", *node));
        auto* reader = thread::create(
            [](void* p) {
                auto& race = *static_cast<Race*>(p);
                for (unsigned i = 0; i < 1000; ++i) {
                    const auto fd = open(*race.files, race.root, "a/race", TU_O_RDONLY);
                    if (fd == -TU_ENOENT)
                        continue;
                    if (fd < 0) {
                        race.failed = true;
                        break;
                    }
                    File* file;
                    if (get(*race.files, fd, TU_RIGHT_STAT, file)) {
                        race.failed = true;
                        break;
                    }
                    tunix_stat status;
                    stat(*file, status);
                    if (status.st_ino != 5 || status.st_nlink > 1)
                        race.failed = true;
                    put(file);
                    if (close(*race.files, fd))
                        race.failed = true;
                    ++race.successes;
                    race.observed.signal();
                }
            },
            &race, {smp::online_count() > 1 ? 1u : 0u});
        require(reader);
        require(race.observed.wait() == thread::WaitResult::ready);
        require(!namespace_unlink(a, "race"));
        for (unsigned i = 0; i < 500; ++i) {
            require(!namespace_link(a, "race", *node));
            thread::yield();
            require(!namespace_rename(a, "race", a, "raced"));
            require(!namespace_unlink(a, "raced"));
        }
        require(!namespace_link(a, "race", *node));
        require(thread::join(*reader) == thread::WaitResult::ready && !race.failed &&
                race.successes);
        require(thread::reap(*reader));
        require(!namespace_unlink(a, "race"));
        release(files);
        release(node);
        release(target);

        struct Walking {
            Path child, a, b;
            bool failed = false;
        } walking{child, a, b};

        auto* walker = thread::create(
            [](void* p) {
                auto& state = *static_cast<Walking*>(p);
                for (unsigned i = 0; i < 1000; ++i) {
                    char name[128];
                    const auto count = path(state.child, name, sizeof(name));
                    if (count <= 0 ||
                        (!equal(name, "/lib/a/child") && !equal(name, "/lib/b/moved")))
                        state.failed = true;
                    Path parent;
                    if (resolve(state.child, "..", parent) ||
                        (parent.get() != state.a.get() && parent.get() != state.b.get()))
                        state.failed = true;
                }
            },
            &walking, {smp::online_count() > 1 ? 1u : 0u});
        require(walker);
        for (unsigned i = 0; i < 250; ++i) {
            require(!namespace_rename(a, "child", b, "moved"));
            thread::yield();
            require(!namespace_rename(b, "moved", a, "child"));
        }
        require(thread::join(*walker) == thread::WaitResult::ready && !walking.failed);
        require(thread::reap(*walker));
        require(!namespace_rename(a, "child", b, "moved"));
        require(path(child, visible, sizeof(visible)) > 0 && equal(visible, "/lib/b/moved"));
        binding.detach();
        require(path(child, visible, sizeof(visible)) == -TU_ENOENT);
        Path original_library;
        require(!resolve(vfs::root(), "/lib/ld-tunix.so", original_library));
        Path parent;
        require(!resolve(child, "..", parent) && parent.get() == b.get());
        require(!namespace_unlink(b, "moved", true));
        char name[64];
        require(path(child, name, sizeof(name)) == -TU_ENOENT);
        require(!namespace_unlink(root, "a", true));
        require(!namespace_unlink(root, "b", true));
    }
    {
        auto x = namespace_root(73), y = namespace_root(74);
        auto xs = make_directory(x, x, "slot", 2);
        auto ys = make_directory(y, y, "slot", 2);
        MountBinding first, second;
        require(!first.attach(ys, x));
        require(second.attach(xs, y) == -TU_EINVAL);
        first.detach();
        // The detached mount still owns its cover until final reclamation.
        // Closing that ownership cycle is forbidden even without a walk cycle.
        require(second.attach(xs, y) == -TU_EINVAL);
        require(!namespace_unlink(x, "slot", true));
        require(!namespace_unlink(y, "slot", true));
    }
    const auto after = namespace_statistics();
    require(before.mounts == after.mounts && before.inodes == after.inodes &&
            before.dentries == after.dentries);
    console::write(
        "vfs: namespace rename/unlink, generations, copied cookies and concurrent lookup passed\n");
}
}
#endif
