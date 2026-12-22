// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/mount_namespace.hpp>
#include <kernel/console.hpp>
#include <kernel/debug.hpp>
#include <kernel/smp.hpp>

#if TUNIX_SELF_TESTS
namespace kernel::vfs {
namespace {
void require(bool okay) {
    if (!okay)
        debug::panic("namespace-lock", "local ancestry lease regression");
}

Path directory_at(const Path& root, const char* name, unsigned inode) {
    auto* node = namespace_inode(root, inode, TU_S_IFDIR | 0755, nullptr);
    require(node);
    Path result;
    require(!namespace_link(root, name, *node, &result));
    release(node);
    return result;
}
}

void namespace_lock_test() {
    auto backing = namespace_root(109), child = namespace_root(110);
    auto cover = directory_at(backing, "slot", 2);
    auto moving = directory_at(backing, "old", 3);
    MountNamespace *left = nullptr, *right = nullptr;
    require(!create_mount_namespace(backing, left));
    auto root = namespace_root(*left);
    Path right_root, right_cwd;
    require(!clone_mount_namespace(*left, root, root, right, right_root, right_cwd));
    Path destination;
    require(!namespace_resolve(*right, right_root, "slot", destination));

    struct Reader {
        MountNamespace* space;
        Path base;
        thread::Completion held{}, resume{};
    } reader{left, root};

    auto* reader_task = thread::create(
        [](void* argument) {
            auto& state = *static_cast<Reader*>(argument);
            NamespaceRead lease(state.space, state.base);
            state.held.signal();
            require(state.resume.wait() == thread::WaitResult::ready);
            // Names remain stable until the backing lease is dropped.
            Path found;
            require(!resolve_locked(state.base, "old", found, nullptr, false, true, nullptr,
                                    nullptr, false, state.space));
        },
        &reader, {smp::online_count() > 1 ? 1u : 0u});
    require(reader_task && reader.held.wait() == thread::WaitResult::ready);
    // The read lease is held throughout: unrelated publication must still run,
    // even though these two private namespaces share filesystem backing.
    Path attachment;
    require(!namespace_attach(*right, destination, child, attachment));
    require(!namespace_detach(*right, attachment));

    struct Writer {
        Path root;
        thread::Completion started{};
        unsigned done = 0;
        long result = 1;
    } writer{backing};

    auto* writer_task = thread::create(
        [](void* argument) {
            auto& state = *static_cast<Writer*>(argument);
            state.started.signal();
            state.result = namespace_rename(state.root, "old", state.root, "new");
            __atomic_store_n(&state.done, 1u, __ATOMIC_RELEASE);
        },
        &writer, {smp::online_count() > 1 ? 1u : 0u});
    require(writer_task && writer.started.wait() == thread::WaitResult::ready);
    for (unsigned i = 0; i < 32; ++i)
        thread::yield();
    require(!__atomic_load_n(&writer.done, __ATOMIC_ACQUIRE));
    reader.resume.signal();
    require(thread::join(*reader_task) == thread::WaitResult::ready && thread::reap(*reader_task));
    require(thread::join(*writer_task) == thread::WaitResult::ready && thread::reap(*writer_task));
    require(!writer.result);
    Path renamed;
    require(!namespace_resolve(*left, root, "new", renamed) && renamed.get() == moving.get());
    release(right);
    release(left);
    require(!namespace_unlink(backing, "slot", true));
    require(!namespace_unlink(backing, "new", true));
    console::write(
        "vfs: local walk leases permit peer publication and exclude backing rename passed\n");
}
}
#endif
