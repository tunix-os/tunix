// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/mount_namespace.hpp>
#include <kernel/debug.hpp>
#include <kernel/console.hpp>
#include <kernel/smp.hpp>
#include <kernel/tuning.hpp>
#include <kernel/owned_array.hpp>

#if TUNIX_SELF_TESTS
namespace kernel::vfs {
namespace mount_detail {
void group_test_budget(size_t);
}

namespace {
void require(bool okay, unsigned line = __builtin_LINE()) {
    if (!okay) {
        KLOG(error, "mount-propagation-test", "line=%u", uint64_t(line));
        debug::panic("mount-propagation-test", "propagation transaction regression");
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

struct Space {
    MountNamespace* owner = nullptr;
    Path root;

    explicit Space(const Path& backing, unsigned flags = 0) {
        require(!create_mount_namespace(backing, owner, flags));
        root = namespace_root(*owner);
    }

    Space(const Space& source) {
        Path cwd;
        require(!clone_mount_namespace(*source.owner, source.root, source.root, owner, root, cwd));
    }

    ~Space() {
        release(owner);
    }

    void close() {
        release(owner);
        owner = nullptr;
    }

    Path find(const char* name) {
        Path result;
        require(!namespace_resolve(*owner, root, name, result));
        return result;
    }

    bool missing(const char* name) {
        Path result;
        return namespace_resolve(*owner, root, name, result) == -TU_ENOENT;
    }
};

struct EventPause {
    MountNamespace* source;
    thread::Completion prepared{}, resume{};
};

EventPause* event_pause;

void race_test() {
    auto a = namespace_root(97), b = namespace_root(98);
    auto slot = directory_at(a, a, "slot", 2);
    for (unsigned pass = 0; pass < 2; ++pass) {
        Space source(a);
        require(!namespace_propagation(*source.owner, source.root, MountPropagation::shared));
        Space peer(source);

        struct Worker {
            MountNamespace* source;
            Path cover, backing, result{};
            long error = 0;
        } worker{source.owner, source.find("slot"), b};

        EventPause pause{source.owner};
        __atomic_store_n(&event_pause, &pause, __ATOMIC_RELEASE);
        auto* task = thread::create(
            [](void* argument) {
                auto& state = *static_cast<Worker*>(argument);
                state.error =
                    namespace_attach(*state.source, state.cover, state.backing, state.result);
            },
            &worker, {smp::online_count() > 1 ? 1u : 0u});
        require(task && pause.prepared.wait() == thread::WaitResult::ready);
        if (!pass)
            require(
                !namespace_propagation(*peer.owner, peer.root, MountPropagation::private_mount));
        else
            peer.close(); // The plan pin retains it through commit, then retires it.
        pause.resume.signal();
        require(thread::join(*task) == thread::WaitResult::ready && thread::reap(*task));
        __atomic_store_n(&event_pause, static_cast<EventPause*>(nullptr), __ATOMIC_RELEASE);
        if (!pass) {
            require(worker.error == -TU_EAGAIN && !worker.result);
            require(source.find("slot").get() == slot.get() &&
                    peer.find("slot").get() == slot.get());
            require(mount_namespace_usage().views == 2);
            require(!namespace_attach(*source.owner, worker.cover, b, worker.result));
            require(peer.find("slot").get() == slot.get());
        } else {
            require(!worker.error && worker.result && mount_namespace_usage().namespaces == 1);
            require(!peer.root.view()->publication);
        }
        require(!namespace_detach(*source.owner, worker.result));
    }
    require(!mount_propagation_groups());
    require(!namespace_unlink(a, "slot", true));
}

void direction_test() {
    auto a = namespace_root(91), b = namespace_root(92), c = namespace_root(93);
    auto slot = directory_at(a, a, "slot", 2);
    auto local = directory_at(a, a, "local", 3);
    auto inside = directory_at(b, b, "inside", 2);
    auto leaf = directory_at(c, c, "leaf", 2);
    {
        Space source(a, mount_noexec);
        require(!namespace_propagation(*source.owner, source.root, MountPropagation::shared));
        Space peer(source), slave(a, mount_readonly);
        require(!namespace_propagation(*slave.owner, slave.root, MountPropagation::shared_slave,
                                       source.root));
        Space slave_peer(slave), downstream(a);
        require(!namespace_propagation(*downstream.owner, downstream.root, MountPropagation::slave,
                                       slave.root));
        Space other_slave(downstream);
        require(slave.root.view()->propagation == slave_peer.root.view()->propagation);
        require(downstream.root.view()->propagation != other_slave.root.view()->propagation);
        require(namespace_propagation(*source.owner, source.root, MountPropagation::slave,
                                      slave.root) == -TU_ELOOP);
        Path published;
        const auto initial = mount_namespace_usage();
        const auto groups = mount_propagation_groups();
        mount_detail::group_test_budget(1);
        const auto refused = namespace_attach(*source.owner, source.find("slot"), b, published);
        mount_detail::group_test_budget(SIZE_MAX);
        require(refused == -TU_ENOMEM && !published && source.find("slot").get() == slot.get() &&
                slave.find("slot").get() == slot.get() && mount_propagation_groups() == groups &&
                mount_namespace_usage().views == initial.views);
        require(!namespace_attach(*source.owner, source.find("slot"), b, published));
        auto slave_mount = slave.find("slot");
        auto old_slave = slave_mount;
        require(peer.find("slot")->node->mount == b->node->mount);
        require(slave_peer.find("slot")->node->mount == b->node->mount);
        require(downstream.find("slot")->node->mount == b->node->mount);
        require(other_slave.find("slot")->node->mount == b->node->mount);
        require((slave_mount.view()->restrictions & (mount_readonly | mount_noexec)) ==
                (mount_readonly | mount_noexec));
        Path nested;
        require(!namespace_attach(*slave.owner, slave.find("slot/inside"), c, nested));
        require(source.missing("slot/inside/leaf") && peer.missing("slot/inside/leaf"));
        require(slave_peer.find("slot/inside/leaf").get() == leaf.get());
        require(downstream.find("slot/inside/leaf").get() == leaf.get());
        require(other_slave.find("slot/inside/leaf").get() == leaf.get());
        require(namespace_detach(*source.owner, published) == -TU_EBUSY);
        require(source.find("slot").get() == b.get());
        require(!namespace_detach(*slave.owner, nested));
        require(!namespace_detach(*slave.owner, slave_mount));
        require(slave.missing("slot/inside") && slave_peer.missing("slot/inside"));
        require(downstream.missing("slot/inside") && other_slave.missing("slot/inside"));
        require(source.find("slot/inside").get() == inside.get());
        require(peer.find("slot/inside").get() == inside.get());
        require(!namespace_detach(*source.owner, published));
        published.reset();
        require(!namespace_attach(*source.owner, source.find("slot"), b, published));
        auto fresh_slave = slave.find("slot");
        require(fresh_slave.get() == old_slave.get() && fresh_slave.view() != old_slave.view());
        char name[64];
        require(namespace_path(*slave.owner, old_slave, name, sizeof(name)) == -TU_ENOENT);
        require(!namespace_detach(*source.owner, published));
        Path local_mount;
        require(!namespace_attach(*downstream.owner, downstream.find("local"), c, local_mount));
        require(other_slave.missing("local/leaf") && slave.missing("local/leaf") &&
                source.missing("local/leaf"));
        require(!namespace_detach(*downstream.owner, local_mount));
        // Retire every upstream member. Downstream master edges keep the old
        // identity alive; the shared-slave peers still propagate among themselves.
        source.close();
        peer.close();
        slave.close();
        Path survivor;
        require(!namespace_attach(*slave_peer.owner, slave_peer.find("local"), c, survivor));
        require(downstream.find("local/leaf").get() == leaf.get());
        require(other_slave.find("local/leaf").get() == leaf.get());
        require(!namespace_detach(*slave_peer.owner, survivor));
    }
    require(!mount_propagation_groups());
    require(!namespace_unlink(a, "slot", true));
    require(!namespace_unlink(a, "local", true));
    require(!namespace_unlink(b, "inside", true));
    require(!namespace_unlink(c, "leaf", true));
}

void capacity_test() {
    auto a = namespace_root(94), b = namespace_root(95), c = namespace_root(96);
    auto slot = directory_at(a, a, "slot", 2);
    auto extra = directory_at(a, a, "extra", 3);
    auto leaf = directory_at(c, c, "leaf", 2);
    constexpr unsigned children = 96;
    char names[children][16]{};
    Path directories[children];
    Path backings[children];
    for (unsigned i = 0; i < children; ++i) {
        names[i][0] = 'x';
        names[i][1] = char('A' + i / 26);
        names[i][2] = char('a' + i % 26);
        directories[i] = directory_at(b, b, names[i], i + 2);
        backings[i] = namespace_root(1000 + i);
    }
    {
        Space source(a);
        require(!namespace_propagation(*source.owner, source.root, MountPropagation::shared));
        Space peer(source);
        Path base;
        require(!namespace_attach(*source.owner, source.find("extra"), b, base));
        auto private_base = peer.find("extra");
        require(!namespace_propagation(*peer.owner, private_base, MountPropagation::private_mount));
        Path retained[children];
        for (unsigned i = 0; i < children; ++i)
            require(!namespace_attach(*peer.owner, private_base.within(directories[i].get()),
                                      backings[i], retained[i]));
        {
            Space large_clone(peer);
            auto base = large_clone.find("extra");
            Path last;
            require(!namespace_resolve(*large_clone.owner, base, names[children - 1], last) &&
                    last.get() == backings[children - 1].get());
            unsigned count;
            require(!namespace_snapshot(*large_clone.owner, nullptr, 0, count) &&
                    count == children + 2);
            OwnedArray<tunix_mount_record> rows;
            require(rows.allocate(count));
            unsigned required = 0;
            require(namespace_snapshot(*large_clone.owner, rows.data, 64, required) == -TU_EAGAIN &&
                    required == children + 2);
            require(!namespace_snapshot(*large_clone.owner, rows.data, count, count) &&
                    count == children + 2);
        }
        auto set_limit = [](uint64_t value) {
            tunix_sysctl_request request{};
            request.version = TUNIX_SYSCTL_VERSION;
            request.bytes = sizeof(request);
            request.operation = TU_SYSCTL_WRITE;
            request.value = value;
            constexpr char name[] = "fs.mount-max";
            __builtin_memcpy(request.name, name, sizeof(name));
            require(!tuning::control(request));
        };
        const auto prior = tuning::get(tuning::mount_max);
        set_limit(children + 2);
        auto usage = mount_namespace_usage();
        const auto groups = mount_propagation_groups();
        Path refused;
        require(namespace_attach(*source.owner, source.find("slot"), c, refused) == -TU_ENOSPC);
        require(!refused && source.missing("slot/leaf") && peer.missing("slot/leaf"));
        require(mount_namespace_usage().views == usage.views &&
                mount_propagation_groups() == groups);
        require(!namespace_detach(*peer.owner, retained[0]));
        require(!namespace_attach(*source.owner, source.find("slot"), c, refused));
        require(source.find("slot/leaf").get() == leaf.get() &&
                peer.find("slot/leaf").get() == leaf.get());
        require(!namespace_detach(*source.owner, refused));
        set_limit(prior);
    }
    require(!mount_propagation_groups());
    require(!namespace_unlink(a, "slot", true));
    require(!namespace_unlink(a, "extra", true));
    for (unsigned i = 0; i < children; ++i)
        require(!namespace_unlink(b, names[i], true));
    require(!namespace_unlink(c, "leaf", true));
    console::write("vfs: cloned and listed 98 attachments with atomic mount quota rollback\n");
}

void many_namespace_fanout_test() {
    auto backing = namespace_root(99), mounted = namespace_root(100);
    auto cover = directory_at(backing, backing, "fanout", 2);
    {
        Space source(backing);
        require(!namespace_propagation(*source.owner, source.root, MountPropagation::shared));
        MountNamespace* peers[95]{};
        for (auto& peer : peers) {
            Path root, cwd;
            require(
                !clone_mount_namespace(*source.owner, source.root, source.root, peer, root, cwd));
        }
        Path attachment;
        require(!namespace_attach(*source.owner, source.find("fanout"), mounted, attachment));
        require(mount_namespace_usage().namespaces == 96 && mount_namespace_usage().views == 192);
        for (auto* peer : peers) {
            Path replica;
            require(!namespace_resolve(*peer, namespace_root(*peer), "fanout", replica) &&
                    replica.get() == mounted.get());
        }
        require(!namespace_detach(*source.owner, attachment));
        attachment.reset();
        for (auto* peer : peers) {
            Path visible;
            require(!namespace_resolve(*peer, namespace_root(*peer), "fanout", visible) &&
                    visible.get() == cover.get());
            release(peer);
        }
    }
    require(!namespace_unlink(backing, "fanout", true));
    console::write("vfs: attach and detach propagated across 96 namespaces\n");
}

void many_groups_test() {
    auto backing = namespace_root(101), mounted = namespace_root(102), leaf = namespace_root(103);
    auto target = directory_at(mounted, mounted, "target", 2);
    constexpr unsigned population = 2100;
    auto name_at = [](unsigned ordinal, char (&name)[5]) {
        for (unsigned i = 0; i < 4; ++i) {
            name[3 - i] = char('a' + ordinal % 26);
            ordinal /= 26;
        }
    };
    {
        Space source(backing);
        Path last;
        for (unsigned i = 0; i < population; ++i) {
            char name[5]{};
            name_at(i, name);
            auto directory = directory_at(backing, backing, name, i + 2);
            last.reset();
            require(!namespace_attach(*source.owner, source.root.within(directory.get()), mounted,
                                      last));
            require(!namespace_propagation(*source.owner, last, MountPropagation::shared));
        }
        require(mount_propagation_groups() == population);
        Space peer(source);
        Path extra;
        require(!namespace_attach(*source.owner, last.within(target.get()), leaf, extra));
        require(mount_propagation_groups() == population + 1);
        char path[] = "aaaa/target";
        char last_name[5]{};
        name_at(population - 1, last_name);
        __builtin_memcpy(path, last_name, 4);
        require(peer.find(path).get() == leaf.get());
        require(!namespace_detach(*source.owner, extra) && peer.find(path).get() == target.get());
    }
    require(!mount_propagation_groups());
    for (unsigned i = 0; i < population; ++i) {
        char name[5]{};
        name_at(i, name);
        require(!namespace_unlink(backing, name, true));
    }
    require(!namespace_unlink(mounted, "target", true));
    console::write("vfs: 2100 live propagation groups, clone and retirement passed\n");
}
}

void mount_event_checkpoint(MountNamespace& source) {
    auto* pause = __atomic_load_n(&event_pause, __ATOMIC_ACQUIRE);
    if (!pause || pause->source != &source)
        return;
    pause->prepared.signal();
    require(pause->resume.wait() == thread::WaitResult::ready);
}

void mount_propagation_test() {
    const auto before = namespace_statistics();
    direction_test();
    capacity_test();
    many_namespace_fanout_test();
    many_groups_test();
    race_test();
    require(!mount_namespace_usage().namespaces && !mount_namespace_usage().views &&
            !mount_propagation_groups());
    const auto after = namespace_statistics();
    require(before.mounts == after.mounts && before.inodes == after.inodes &&
            before.dentries == after.dentries);
    console::write(
        "vfs: shared/slave direction, atomic fanout, quotas and master retirement passed\n");
}
}
#endif
