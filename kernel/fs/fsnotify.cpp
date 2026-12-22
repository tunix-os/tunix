// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

// Event ordering and object/parent distinctions follow Linux v6.12
// include/linux/fsnotify.h and fs/notify/fsnotify.c. Tunix owns the lifetime
// model: a weak mark retains cache identity without pinning a mount view.
#include "fsnotify_internal.hpp"
#include <kernel/vfs.hpp>

namespace kernel::vfs::fsnotify {
namespace {
// Stripes bound contention only. Neither watches nor events consume stripe IDs.
// The control order is inode stripe -> observer -> backing list. The separate
// name stripe only protects a bounded name copy and parent pin, never dispatch.
struct alignas(64) Stripe {
    thread::Mutex inode;
    SpinLock backing;
    SpinLock name;
};

constinit Stripe locks[256];

// Only thread-context VFS operations acquire these short auxiliary locks.
// Interrupt handlers never touch marks or dentry aliases.
struct Locked {
    SpinLock& lock;

    explicit Locked(SpinLock& value) : lock(value) {
        lock.lock();
    }

    ~Locked() {
        lock.unlock();
    }

    Locked(const Locked&) = delete;
};

Stripe& hash(uintptr_t key) {
    return locks[((key >> 4) ^ (key >> 12)) % (sizeof(locks) / sizeof(*locks))];
}

// Namespace events already have a stable parent. Only these six operations
// may need the name stripe, and only when a directory on this backing cares.
constexpr uint32_t location_mask = TU_IN_ACCESS | TU_IN_MODIFY | TU_IN_ATTRIB | TU_IN_CLOSE_WRITE |
                                   TU_IN_CLOSE_NOWRITE | TU_IN_OPEN;
static_assert(location_mask == (1u << (sizeof(Mount::child_counts) / sizeof(uint64_t))) - 1);

void adjust_children(Mount& mount, uint32_t before, uint32_t after) {
    auto mask = __atomic_load_n(&mount.child_interest, __ATOMIC_RELAXED);
    for (uint32_t changed = (before ^ after) & location_mask; changed; changed &= changed - 1) {
        const unsigned index = __builtin_ctz(changed);
        const auto bit = 1u << index;
        if (after & bit) {
            ++mount.child_counts[index];
            mask |= bit;
        } else if (!--mount.child_counts[index]) {
            mask &= ~bit;
        }
    }
    __atomic_store_n(&mount.child_interest, mask, __ATOMIC_RELEASE);
}

void dispatch(Node& node, const Event& event) {
    const auto current = epoch(*node.mount);
    for (auto* mark = node.marks; mark;) {
        auto* next = mark->next;
        if (mark->epoch != current) {
            // Retirement normally owns this delivery. Final inode destruction
            // can beat it, in which case drain here before memory is reused.
            if (event.final)
                mark->deliver(*mark, {.mask = TU_IN_UNMOUNT, .final = true});
        } else if (event.final || (mark->mask & event.mask)) {
            mark->deliver(*mark, event);
        }
        mark = next;
    }
}

void emit(Node& node, const Event& event) {
    Guard lock(stripe(uintptr_t(&node)));
    dispatch(node, event);
}
}

thread::Mutex& stripe(uintptr_t key) {
    return hash(key).inode;
}

void update(Mark& mark, uint32_t mask) {
    auto& node = *mark.node;
    if (directory(node)) {
        Locked lock(hash(uintptr_t(node.mount)).backing);
        adjust_children(*node.mount, mark.mask, mask);
    }
    mark.mask = mask;
    // This summary can overestimate while several observers share the inode.
    // Actual delivery always checks the individual mask. Avoid quadratic
    // rescans during one-shot fan-out or mass retirement.
    if (node.marks == &mark && !mark.next)
        __atomic_store_n(&node.notify_mask, mask, __ATOMIC_RELEASE);
    else
        __atomic_fetch_or(&node.notify_mask, mask, __ATOMIC_RELEASE);
}

void attach(Node& node, Mark& mark) {
    mark.node = &node;
    mark.epoch = epoch(*node.mount);
    mark.next = node.marks;
    if (mark.next)
        mark.next->previous = &mark.next;
    mark.previous = &node.marks;
    node.marks = &mark;
    auto& mount = *node.mount;
    {
        Locked lock(hash(uintptr_t(&mount)).backing);
        mark.mount_next = mount.notification_head;
        if (mark.mount_next)
            mark.mount_next->mount_previous = &mark.mount_next;
        mark.mount_previous = &mount.notification_head;
        mount.notification_head = &mark;
        if (directory(node))
            adjust_children(mount, 0, mark.mask);
    }
    __atomic_fetch_or(&node.notify_mask, mark.mask, __ATOMIC_RELEASE);
}

void detach(Mark& mark) {
    auto& node = *mark.node;
    auto& mount = *node.mount;
    {
        Locked lock(hash(uintptr_t(&mount)).backing);
        *mark.mount_previous = mark.mount_next;
        if (mark.mount_next)
            mark.mount_next->mount_previous = mark.mount_previous;
        if (directory(node))
            adjust_children(mount, mark.mask, 0);
    }
    *mark.previous = mark.next;
    if (mark.next)
        mark.next->previous = mark.previous;
    // A concurrent final release can destroy the node as soon as it sees zero.
    if (!node.marks || !node.marks->next)
        __atomic_store_n(&node.notify_mask, node.marks ? node.marks->mask : 0, __ATOMIC_RELEASE);
}

void evict(Node& node) {
    emit(node, {.mask = TU_IN_DELETE_SELF, .final = true});
}

void begin_unmount(Mount& mount, Mark*& retired) {
    // Topology admission excludes new marks until after this handoff. Any
    // later publication gets a fresh epoch and a separate list.
    Locked guard(hash(uintptr_t(&mount)).backing);
    if (!mount.notification_head)
        return;
    retired = mount.notification_head;
    retired->mount_previous = &retired;
    mount.notification_head = nullptr;
    __atomic_add_fetch(&mount.notification_epoch, uint64_t(1), __ATOMIC_RELEASE);
}

void finish_unmount(Mount& mount, Mark*& retired) {
    // Explicit removal and final orphan release can still drain this list.
    // Carry only the stripe key across the handoff. Revalidate under both
    // locks, then drop the short lock before calling an observer.
    auto& list = hash(uintptr_t(&mount)).backing;
    for (;;) {
        uintptr_t key;
        {
            Locked lock(list);
            if (!retired)
                return;
            key = uintptr_t(retired->node);
        }
        Guard guard(stripe(key));
        Mark* mark;
        {
            Locked lock(list);
            mark = retired;
            if (!mark)
                return;
            if (uintptr_t(mark->node) != key)
                continue;
        }
        mark->deliver(*mark, {.mask = TU_IN_UNMOUNT, .final = true});
    }
}

void inode_event(Node& node, uint32_t mask) {
    // An overwritten directory loses a link. inotify historically omits
    // ISDIR on MOVE_SELF and DELETE_SELF, but includes it on ATTRIB.
    if ((mask & TU_IN_ATTRIB) && directory(node))
        mask |= TU_IN_ISDIR;
    emit(node, {mask});
}

void child_event(Node& node, const char* name, uint32_t mask, uint32_t cookie) {
    emit(node, {mask, cookie, name});
}

static uint32_t move_cookie() {
    static uint32_t next;
    uint32_t cookie;
    do {
        cookie = __atomic_add_fetch(&next, 1u, __ATOMIC_RELAXED);
    } while (!cookie);
    return cookie;
}

void moved(Node& from, const char* old_name, Node& to, Dentry& source, Dentry* victim) {
    if (interested(from, TU_IN_MOVED_FROM) || interested(to, TU_IN_MOVED_TO)) {
        const auto cookie = move_cookie();
        const auto flag = directory(source) ? TU_IN_ISDIR : 0;
        child(from, old_name, TU_IN_MOVED_FROM | flag, cookie);
        child(to, source.name, TU_IN_MOVED_TO | flag, cookie);
    }
    if (victim && victim->node != source.node)
        inode(*victim->node, TU_IN_ATTRIB);
    inode(*source.node, TU_IN_MOVE_SELF);
}

void move_name(Dentry& entry, Dentry& destination, const char* name) {
    Locked lock(hash(uintptr_t(&entry)).name);
    entry.parent = &destination;
    for (size_t i = 0; (entry.mutable_name[i] = name[i]); ++i) {
    }
}

void location_event(Dentry& entry, uint32_t mask) {
    // Reads and closes need not own the namespace, and may be completing
    // through a renamed or unlinked alias. Never take the (nonrecursive)
    // topology lease here. Only copy the name if the parent is interested.
    auto& node = *entry.node;
    Node* parent = nullptr;
    char name[TU_NAME_MAX + 1];
    bool unlinked;
    if (__atomic_load_n(&node.mount->child_interest, __ATOMIC_ACQUIRE) & mask) {
        Locked lock(hash(uintptr_t(&entry)).name);
        unlinked = !__atomic_load_n(&entry.linked, __ATOMIC_ACQUIRE);
        if (entry.parent && entry.parent != &entry && interested(*entry.parent->node, mask)) {
            parent = entry.parent->node;
            retain(*parent);
            for (size_t i = 0; (name[i] = entry.name[i]); ++i) {
            }
        }
    } else {
        unlinked = !__atomic_load_n(&entry.linked, __ATOMIC_ACQUIRE);
    }
    const auto event = mask | (directory(node) ? TU_IN_ISDIR : 0);
    if (parent) {
        emit(*parent, {event, 0, name, unlinked});
        release(parent);
    }
    if (interested(node, mask))
        emit(node, {event, 0, nullptr, unlinked});
}
}
