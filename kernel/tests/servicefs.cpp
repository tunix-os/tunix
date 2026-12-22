// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/servicefs.hpp>
#include <kernel/mount_namespace.hpp>
#include <kernel/vfs_namespace.hpp>
#include <kernel/debug.hpp>
#include <kernel/owned_array.hpp>
#include <kernel/console.hpp>
#include <kernel/clock.hpp>

#if TUNIX_SELF_TESTS
namespace kernel::servicefs {
namespace {
void require(bool okay, unsigned line = __builtin_LINE()) {
    if (!okay) {
        KLOG(error, "servicefs-test", "line=%u", uint64_t(line));
        debug::panic("servicefs-test", "snapshot/lifetime regression");
    }
}

struct Peer {
    Instance* state;
    thread::Completion pending{}, retired{};
};

constexpr Entry manifest[]{{0, 0, "root"}, {0, 1, "snapshot"}};
}

void scoped_test() {
    const auto before = retained_instances();
    auto backing = vfs::namespace_root(112);
    auto* node = vfs::namespace_inode(backing, 2, TU_S_IFDIR | 0755, nullptr);
    require(node);
    vfs::Path directory;
    require(!vfs::namespace_link(backing, "compat", *node, &directory));
    vfs::release(node);
    vfs::MountNamespace *left = nullptr, *right = nullptr;
    require(!vfs::create_mount_namespace(backing, left));
    auto root = vfs::namespace_root(*left);
    vfs::Path cover;
    require(!vfs::namespace_resolve(*left, root, "compat", cover));
    auto* state = create(manifest, 2, 113);
    require(state && !publish(*state, *left, cover));
    vfs::Path right_root, right_cwd, old_directory;
    require(!vfs::clone_mount_namespace(*left, root, root, right, right_root, right_cwd));
    require(!vfs::namespace_resolve(*right, right_root, "compat", old_directory));
    require(vfs::mount_restrictions(old_directory) == vfs::mount_restriction_mask);
    vfs::MountNamespace* copies[40]{};
    for (auto& copy : copies) {
        vfs::Path copy_root, copy_cwd;
        require(
            !vfs::clone_mount_namespace(*right, right_root, right_root, copy, copy_root, copy_cwd));
    }
    auto* provider = thread::create(
        [](void* argument) {
            auto& instance = *static_cast<Instance*>(argument);
            Request request;
            require(!fetch(instance, request, clock::now() + 1000000000ull));
            require(!reply(instance, request.id, "old snapshot", 12));
        },
        state);
    require(provider);
    auto* files = vfs::create_files();
    require(files);
    const auto fd = vfs::open(*files, right_root, "compat/snapshot", TU_O_RDONLY, nullptr, false, 0,
                              0, false, right);
    require(fd >= 0);
    require(thread::join(*provider) == thread::WaitResult::ready && thread::reap(*provider));
    vfs::File* file;
    require(!vfs::get(*files, fd, TU_RIGHT_READ, file));
    retire(*state);
    release(state);
    for (auto* copy : copies) {
        vfs::Path visible;
        require(!vfs::namespace_resolve(*copy, vfs::namespace_root(*copy), "compat", visible) &&
                visible.get() == directory.get());
        vfs::release(copy);
    }
    vfs::Path found;
    require(!vfs::namespace_resolve(*left, root, "compat", found) &&
            found.get() == directory.get());
    found = {};
    require(!vfs::namespace_resolve(*right, right_root, "compat", found) &&
            found.get() == directory.get());
    found = {};
    require(vfs::namespace_resolve(*right, old_directory, "snapshot", found) == -TU_EIO);
    require(!old_directory.view()->publication);
    auto* replacement = create(manifest, 2, 114);
    require(replacement && !publish(*replacement, *left, cover));
    require(!vfs::namespace_resolve(*left, root, "compat", found) &&
            found.view() != old_directory.view());
    found = {};
    require(vfs::namespace_resolve(*right, old_directory, "snapshot", found) == -TU_EIO);
    char bytes[16]{};
    vfs::Transfer copy{bytes,
                       [](void* out, size_t, const void* source, size_t count) {
                           __builtin_memcpy(out, source, count);
                           return true;
                       },
                       nullptr};
    require(vfs::read(*file, copy, sizeof(bytes)) == 12 &&
            !__builtin_memcmp(bytes, "old snapshot", 12));
    retire(*replacement);
    release(replacement);
    vfs::put(file);
    vfs::close(*files, fd);
    vfs::release(files);
    old_directory = {};
    vfs::release(left);
    vfs::release(right);
    root = {};
    right_root = {};
    right_cwd = {};
    cover = {};
    require(!vfs::namespace_unlink(backing, "compat", true));
    require(retained_instances() == before);
    console::write(
        "servicefs: scoped private clones, provider retirement and stale replacement passed\n");
}

void self_test() {
    scoped_test();
    const auto before = retained_instances();
    Entry malformed[]{{0, 0, "root"}, {1, 1, "bad"}};
    require(!create(malformed, 2, 81));
    auto* state = create(manifest, 2, 81);
    require(state && retained_instances() == before + 1);
    vfs::Path covered;
    require(!vfs::resolve(vfs::root(), "/lib", covered));
    require(!publish(*state, covered));
    Peer peer{state};
    auto* provider = thread::create(
        [](void* pointer) {
            auto& peer = *static_cast<Peer*>(pointer);
            Request request;
            require(!fetch(*peer.state, request, clock::now() + 1000000000ull));
            require(request.key == 1 && request.credentials.user.effective == 123);
            const auto id = request.id;
            require(requeue(*peer.state, id)); // A failed userspace copyout is retryable.
            require(!fetch(*peer.state, request, clock::now() + 1000000000ull) && request.id == id);
            require(!reply(*peer.state, id, "snapshot", 8));
            require(reply(*peer.state, id, "duplicate", 9) == -TU_EINVAL);
            require(!fetch(*peer.state, request, clock::now() + 1000000000ull));
            require(request.id != id);
            peer.pending.signal();
            require(peer.retired.wait() == thread::WaitResult::ready);
            require(reply(*peer.state, request.id, "late", 4) == -TU_EIO);
        },
        &peer);
    require(provider);
    auto* files = vfs::create_files();
    require(files);
    security::Credentials credentials;
    credentials.user.effective = 123;
    const auto fd = vfs::open(*files, vfs::root(), "/lib/snapshot", TU_O_RDONLY, &credentials);
    require(fd >= 0);
    vfs::File* file;
    require(!vfs::get(*files, fd, TU_RIGHT_READ, file));
    tunix_stat metadata;
    vfs::stat(*file, metadata);
    require(metadata.st_size == 8 && vfs::seek(*file, 0, TU_SEEK_END) == 8);
    require(vfs::seek(*file, 0, TU_SEEK_SET) == 0);
    vfs::Transfer rejected{nullptr, [](void*, size_t, const void*, size_t) { return false; },
                           nullptr};
    require(vfs::read(*file, rejected, 8) == -TU_EFAULT && file->position == 0);
    char output[16]{};
    vfs::Transfer copied{output,
                         [](void* destination, size_t, const void* source, size_t bytes) {
                             __builtin_memcpy(destination, source, bytes);
                             return true;
                         },
                         nullptr};
    require(vfs::read(*file, copied, sizeof(output)) == 8 &&
            !__builtin_memcmp(output, "snapshot", 8));
    const auto directory = vfs::open(*files, vfs::root(), "/lib", TU_O_RDONLY | TU_O_DIRECTORY);
    require(directory >= 0);
    vfs::File* old_directory;
    require(!vfs::get(*files, directory, TU_RIGHT_READDIR, old_directory));

    tunix_dirent parent_record{};
    vfs::Transfer directory_copy{&parent_record,
                                 [](void* destination, size_t, const void* source, size_t bytes) {
                                     __builtin_memcpy(destination, source, bytes);
                                     return true;
                                 },
                                 nullptr};
    require(vfs::entries(*old_directory, directory_copy, sizeof(parent_record)) ==
            sizeof(parent_record));
    require(vfs::entries(*old_directory, directory_copy, sizeof(parent_record)) ==
            sizeof(parent_record));
    vfs::Path actual_parent;
    require(!vfs::resolve(old_directory->entry, "..", actual_parent));
    tunix_stat parent_metadata;
    vfs::stat(*actual_parent, parent_metadata);
    require(parent_record.d_ino == parent_metadata.st_ino && parent_record.d_name[0] == '.' &&
            parent_record.d_name[1] == '.');

    struct Waiting {
        vfs::Files* files;
        long result = 0;
    } waiting{files};

    auto* opener = thread::create(
        [](void* pointer) {
            auto& state = *static_cast<Waiting*>(pointer);
            state.result = vfs::open(*state.files, vfs::root(), "/lib/snapshot", TU_O_RDONLY);
        },
        &waiting);
    require(opener && peer.pending.wait() == thread::WaitResult::ready);
    retire(*state);
    peer.retired.signal();
    require(thread::join(*opener) == thread::WaitResult::ready && waiting.result == -TU_EIO);
    require(thread::reap(*opener));
    require(thread::join(*provider) == thread::WaitResult::ready && thread::reap(*provider));
    release(state);
    require(retained_instances() == before + 1); // Files and old directory retain backing.
    require(vfs::seek(*file, 0, TU_SEEK_SET) == 0 && vfs::read(*file, copied, 8) == 8);
    // New publication never retargets an old directory's immutable mount.
    auto* replacement = create(manifest, 2, 82);
    require(replacement && !publish(*replacement, covered));
    require(vfs::open(*files, old_directory->entry, "snapshot", TU_O_RDONLY) == -TU_EIO);
    Waiting expiring{files};
    auto* timed = thread::create(
        [](void* pointer) {
            auto& state = *static_cast<Waiting*>(pointer);
            state.result = vfs::open(*state.files, vfs::root(), "/lib/snapshot", TU_O_RDONLY);
        },
        &expiring);
    Request expired;
    require(timed && !fetch(*replacement, expired, clock::now() + 1000000000ull));
    require(thread::join(*timed) == thread::WaitResult::ready && expiring.result == -TU_EIO);
    require(thread::reap(*timed));
    require(reply(*replacement, expired.id, "late", 4) == -TU_EINVAL);
    require(fetch(*replacement, expired, clock::now()) == -TU_EAGAIN);

    // Exceed both former admission ceilings, keeping successful snapshots
    // open while retirement wakes the other admitted callers.
    constexpr unsigned simultaneous = 40, completed = 36;
    OwnedArray<Waiting> queued;
    require(queued.allocate(simultaneous));
    thread::Thread* openers[simultaneous]{};
    uint64_t ids[simultaneous]{};
    for (unsigned i = 0; i < simultaneous; ++i) {
        queued[i].files = files;
        openers[i] = thread::create(
            [](void* pointer) {
                auto& state = *static_cast<Waiting*>(pointer);
                state.result = vfs::open(*state.files, vfs::root(), "/lib/snapshot", TU_O_RDONLY);
            },
            &queued[i]);
        Request request;
        require(openers[i] && !fetch(*replacement, request, clock::now() + 1000000000ull));
        ids[i] = request.id;
        require(ids[i] && (i == 0 || ids[i] > ids[i - 1]));
    }
    constexpr size_t large_bytes = 96 * 1024;
    vfs::Transfer bad_payload{nullptr, nullptr, [](void*, size_t, void*, size_t) { return false; }};
    require(reply(*replacement, ids[0], bad_payload, large_bytes) == -TU_EFAULT);
    vfs::Transfer payload{nullptr, nullptr, [](void*, size_t, void* out, size_t size) {
                              __builtin_memset(out, 'z', size);
                              return true;
                          }};
    require(!reply(*replacement, ids[0], payload, large_bytes));
    for (unsigned i = 0; i < completed; ++i) {
        if (i)
            require(!reply(*replacement, ids[i], "snapshot", 8));
        require(thread::join(*openers[i]) == thread::WaitResult::ready && queued[i].result >= 0);
        require(thread::reap(*openers[i]));
    }
    retire(*replacement);
    for (unsigned i = completed; i < simultaneous; ++i) {
        require(thread::join(*openers[i]) == thread::WaitResult::ready &&
                queued[i].result == -TU_EIO);
        require(thread::reap(*openers[i]));
        require(!requeue(*replacement, ids[i]));
    }
    vfs::File* large_snapshot;
    require(!vfs::get(*files, queued[0].result, TU_RIGHT_READ, large_snapshot));
    vfs::stat(*large_snapshot, metadata);
    require(metadata.st_size == large_bytes &&
            vfs::seek(*large_snapshot, -1, TU_SEEK_END) == long(large_bytes - 1) &&
            vfs::read(*large_snapshot, copied, 1) == 1 && output[0] == 'z');
    vfs::put(large_snapshot);
    for (unsigned i = 0; i < completed; ++i)
        require(!vfs::close(*files, queued[i].result));
    release(replacement);
    vfs::put(old_directory);
    vfs::put(file);
    require(!vfs::close(*files, directory) && !vfs::close(*files, fd));
    require(retained_instances() == before);
    OwnedArray<Entry> expanded;
    require(expanded.allocate(65));
    expanded[0] = manifest[0];
    for (unsigned i = 1; i < expanded.size; ++i)
        expanded[i] = {0, 0, {'d', char('0' + i / 10), char('0' + i % 10), 0}};
    auto* large = create(expanded.data, expanded.size, 85);
    require(large && !publish(*large, covered));
    auto final = vfs::open(*files, vfs::root(), "/lib/d64", TU_O_RDONLY);
    require(final >= 0 && !vfs::close(*files, final));
    retire(*large);
    release(large);
    vfs::release(files);
    Instance* held_instances[16]{};
    for (auto& held : held_instances) {
        held = create(manifest, 2, 83);
        require(held);
    }
    for (auto* held : held_instances) {
        retire(*held);
        release(held);
    }
    require(retained_instances() == before);
    console::write("servicefs: snapshot RPC, rollback, retirement and stale mount tests passed\n");
}
}
#endif
