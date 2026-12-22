// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Linux v6.12 fs/notify/inotify/inotify_user.c is the policy reference.
// A Tunix instance belongs to an open description. Each mark participates
// in the inode's fan-out list and in instance-local indices for lookup by
// descriptor (remove) and inode incarnation (add, replace and mask update).
#include "fsnotify_internal.hpp"
#include "inotify_queue.hpp"
#include <kernel/inotify.hpp>
#include <kernel/heap.hpp>
#include <tunix/ioctl.h>
#include "../proc/user_resources.hpp"
#include <new>

namespace kernel::vfs::inotify {
namespace {
using fsnotify::Guard;

struct Watch : fsnotify::Mark {
    ObjectNode by_id, by_inode;
    task_resource::Ticket charge;
    int wd;
    uint32_t flags;
};

struct Instance {
    Queue queue;
    ObjectIndex watches, inodes;
    task_resource::Ticket charge;
    user::UserAccount* owner;
    int cursor = 1;
    bool retiring = false;

    Watch* lookup(int wd) {
        const auto* found = watches.find(wd);
        return found ? static_cast<Watch*>(found->object) : nullptr;
    }

    int next() {
        const int first = cursor;
        do {
            const int candidate = cursor;
            cursor = candidate == INT32_MAX ? 1 : candidate + 1;
            if (!lookup(candidate))
                return candidate;
        } while (cursor != first);
        return -TU_ENOSPC;
    }
};

Instance& instance(File& file) {
    return *static_cast<Instance*>(file.context);
}

// Both locks are held. Only the instance owns the numeric ID. IN_IGNORED
// must precede any event for a newly allocated watch reusing the number.
void withdraw(Instance& owner, Watch& watch) {
    if (!owner.retiring)
        owner.queue.push(watch.wd, TU_IN_IGNORED);
    if (!owner.watches.remove(watch.by_id) || !owner.inodes.remove(watch.by_inode))
        debug::panic("inotify", "lost descriptor");
    fsnotify::detach(watch);
    user::release_watch(*owner.owner);
    watch.~Watch();
    memory::deallocate(&watch);
}

void deliver(fsnotify::Mark& mark, const fsnotify::Event& event) {
    auto& watch = static_cast<Watch&>(mark);
    auto& owner = *static_cast<Instance*>(watch.observer);
    Guard lock(owner.queue.gate);
    const bool selected =
        (watch.mask & event.mask) && !(event.unlinked && (watch.flags & TU_IN_EXCL_UNLINK));
    if (selected && !owner.retiring)
        owner.queue.push(watch.wd, event.mask, event.cookie, event.name);
    if (event.final || (selected && (watch.flags & TU_IN_ONESHOT)))
        withdraw(owner, watch);
}

// Caller holds a description pin. Never take the inode stripe while holding
// the instance mutex. The watch may be removed by a concurrent callback and
// its number and address reused; revalidate its nonrecycled ticket as well.
bool erase(Instance& owner, int wd) {
    uintptr_t key;
    uint64_t identity;
    {
        Guard lock(owner.queue.gate);
        auto* watch = owner.lookup(wd);
        if (!watch)
            return false;
        key = uintptr_t(watch->node);
        identity = watch->charge.identity();
    }
    Guard stripe(fsnotify::stripe(key));
    Guard lock(owner.queue.gate);
    auto* watch = owner.lookup(wd);
    if (!watch || watch->charge.identity() != identity)
        return false;
    withdraw(owner, *watch);
    return true;
}

void release(File& file) {
    auto& owner = instance(file);
    for (;;) {
        int wd;
        {
            Guard lock(owner.queue.gate);
            owner.retiring = true;
            auto* first = owner.watches.lower_bound(0);
            if (!first)
                break;
            wd = static_cast<Watch*>(first->object)->wd;
        }
        erase(owner, wd);
    }
    user::release_inotify(*owner.owner);
    owner.~Instance();
    memory::deallocate(&owner);
}

long control(File& file, uint64_t command, Transfer& transfer, uint64_t argument) {
    auto& owner = instance(file);
    if (command == TU_FIONREAD) {
        const auto bytes = owner.queue.size();
        if (bytes > INT32_MAX)
            return -TU_EOVERFLOW;
        const auto value = int(bytes);
        return transfer.out(transfer.context, 0, &value, sizeof(value)) ? 0 : -TU_EFAULT;
    }
    if (command == TU_INOTIFY_IOC_SETNEXTWD) {
        if (!argument || argument > INT32_MAX)
            return -TU_EINVAL;
        Guard lock(owner.queue.gate);
        owner.cursor = int(argument);
        return 0;
    }
    return -TU_ENOTTY;
}

const Operations operations{
    .read = [](File& f, Transfer& t, size_t bytes) { return instance(f).queue.read(f, t, bytes); },
    .write = nullptr,
    .ioctl = control,
    .release = release,
    .ready = [](File& f) { return instance(f).queue.ready(); },
    .source = [](File& f) { return &instance(f).queue.events; },
    .stat =
        [](File& f, tunix_stat& out) {
            out.st_mode = 0600;
            out.st_nlink = 1;
            out.st_ino = instance(f).charge.identity();
        },
    .transferable = true, // Only weak marks and copied records, no outgoing FD edges.
    .close_last = [](File& f) { instance(f).queue.close(); },
};

template <class T> T* allocate(size_t bytes = sizeof(T)) {
    task_resource::Ticket charge;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               bytes) != task_resource::Error::none)
        return nullptr;
    auto* storage = memory::allocate(sizeof(T), alignof(T));
    if (!storage)
        return nullptr;
    auto* object = new (storage) T{};
    charge.commit();
    object->charge = static_cast<task_resource::Ticket&&>(charge);
    return object;
}
}

uint64_t watch_default(uint64_t managed_bytes) {
    // Linux's 1% heuristic charges a mark and twice the size of a VFS inode.
    const auto count = managed_bytes / 100 / (sizeof(Watch) + 2 * sizeof(Node));
    return count < 8192 ? 8192 : count > 1048576 ? 1048576 : count;
}

long create(Files& files, unsigned flags, uint32_t uid) {
    if (flags & ~(TU_O_NONBLOCK | TU_O_CLOEXEC))
        return -TU_EINVAL;
    auto* owner = allocate<Instance>(sizeof(Instance) + sizeof(File));
    if (!owner)
        return -TU_ENOMEM;
    const auto error = user::reserve_inotify(uid, owner->owner);
    auto* storage = error ? nullptr : memory::allocate(sizeof(File), alignof(File));
    if (!storage) {
        if (!error)
            user::release_inotify(*owner->owner);
        owner->~Instance();
        memory::deallocate(owner);
        return error ? error : -TU_ENOMEM;
    }
    auto* file = new (storage) File{};
    file->flags = TU_O_RDONLY | (flags & TU_O_NONBLOCK);
    file->context = owner;
    file->operations = &operations;
    const auto fd = install_reference(files, *file, flags & TU_O_CLOEXEC,
                                      TU_RIGHT_READ | TU_RIGHT_IOCTL | TU_RIGHT_STAT |
                                          TU_RIGHT_POLL | TU_RIGHT_SETFL | TU_RIGHT_TRANSFER);
    put(file);
    return fd;
}

long validate(File& file, uint32_t mask) {
    constexpr uint32_t allowed = TU_IN_ALL_EVENTS | TU_IN_ONLYDIR | TU_IN_DONT_FOLLOW |
                                 TU_IN_EXCL_UNLINK | TU_IN_MASK_ADD | TU_IN_MASK_CREATE |
                                 TU_IN_ONESHOT | TU_IN_IGNORED | TU_IN_Q_OVERFLOW | TU_IN_UNMOUNT |
                                 TU_IN_ISDIR;
    if (file.operations != &operations || !mask || (mask & ~allowed) ||
        ((mask & TU_IN_MASK_ADD) && (mask & TU_IN_MASK_CREATE)))
        return -TU_EINVAL;
    return 0;
}

long watch(File& file, const Path& path, uint32_t mask, const security::Credentials& credentials) {
    auto& node = *path->node;
    if ((mask & TU_IN_ONLYDIR) && !directory(node))
        return -TU_ENOTDIR;
    if (!permitted(node, credentials, 4))
        return -TU_EACCES;
    if (path.view() && !path.view()->publication)
        return -TU_ENOENT;
    if (node.transient_identity)
        return -TU_ENOTSUP;
    auto& owner = instance(file);
    Guard stripe(fsnotify::stripe(uintptr_t(&node)));
    Guard lock(owner.queue.gate);
    const uint32_t events = (mask & TU_IN_ALL_EVENTS) | TU_IN_UNMOUNT;
    const uint32_t flags = mask & (TU_IN_EXCL_UNLINK | TU_IN_ONESHOT);
    // Registration must not scan other subscribers. A detached backing can
    // be published again before its old IN_UNMOUNT callbacks have drained.
    const auto key =
        (static_cast<unsigned __int128>(fsnotify::epoch(*node.mount)) << 64) | uintptr_t(&node);
    if (auto* match = owner.inodes.find(key)) {
        if (mask & TU_IN_MASK_CREATE)
            return -TU_EEXIST;
        auto& existing = *static_cast<Watch*>(match->object);
        fsnotify::update(existing, events | ((mask & TU_IN_MASK_ADD) ? existing.mask : 0));
        existing.flags = flags | ((mask & TU_IN_MASK_ADD) ? existing.flags : 0);
        return existing.wd;
    }
    const int wd = owner.next();
    if (wd < 0 || !user::reserve_watch(*owner.owner))
        return -TU_ENOSPC;
    auto* mark = allocate<Watch>();
    if (!mark) {
        user::release_watch(*owner.owner);
        return -TU_ENOMEM;
    }
    mark->wd = wd;
    mark->mask = events;
    mark->flags = flags;
    mark->observer = &owner;
    mark->deliver = deliver;
    if (!owner.watches.insert(mark->by_id, wd, mark) ||
        !owner.inodes.insert(mark->by_inode, key, mark))
        debug::panic("inotify", "duplicate watch descriptor");
    fsnotify::attach(node, *mark);
    return wd;
}

long remove(File& file, int wd) {
    if (file.operations != &operations || wd <= 0)
        return -TU_EINVAL;
    return erase(instance(file), wd) ? 0 : -TU_EINVAL;
}
}
