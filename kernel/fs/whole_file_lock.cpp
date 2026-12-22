// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "../proc/user_internal.hpp"
#include <kernel/heap.hpp>
#include <kernel/vfs_nodes.hpp>
#include <kernel/whole_file_lock.hpp>
#include <new>

namespace kernel::vfs {

struct WholeFileLocks {
    task_resource::Ticket charge;
    thread::WaitQueue changed;
    uint64_t revision = 0;
    size_t users = 0;        ///< Syscalls holding a live reference, including parked callers.
    size_t descriptions = 0; ///< Open participants, including between lock operations.
    size_t waiters = 0;      ///< Callers that have entered or may enter the wait queue.
    size_t readers = 0;
    bool writer = false;
};

namespace {

struct alignas(64) Shard {
    SpinLock lock;
};

Shard shards[64];

SpinLock& shard(const Node& node) {
    // Hash the canonical inode object. The shard count affects contention only.
    const auto address = reinterpret_cast<uintptr_t>(&node);
    return shards[((address >> 5) ^ (address >> 13)) % 64].lock;
}

void destroy(WholeFileLocks* state) {
    if (state) {
        state->~WholeFileLocks();
        memory::deallocate(state);
    }
}

WholeFileLocks* take(Node& node, bool create) {
    {
        LockedIrq guard(shard(node));
        if (auto* state = node.whole_file_locks) {
            ++state->users;
            return state;
        }
    }
    if (!create)
        return nullptr;

    task_resource::Ticket charge;
    if (task_resource::reserve(charge, task_resource::Kind::metadata, task_resource::Origin::user,
                               sizeof(WholeFileLocks)) != task_resource::Error::none)
        return nullptr;
    auto* storage = memory::allocate(sizeof(WholeFileLocks), alignof(WholeFileLocks));
    if (!storage)
        return nullptr;
    auto* prepared = new (storage) WholeFileLocks;
    charge.commit();
    prepared->charge = static_cast<task_resource::Ticket&&>(charge);

    WholeFileLocks* result;
    {
        LockedIrq guard(shard(node));
        result = node.whole_file_locks;
        if (!result) {
            node.whole_file_locks = result = prepared;
            prepared = nullptr;
        }
        ++result->users;
    }
    destroy(prepared);
    return result;
}

WholeFileLocks* detach_idle(Node& node, WholeFileLocks& state) {
    if (state.users || state.descriptions)
        return nullptr;
    node.whole_file_locks = nullptr;
    return &state;
}

struct Lease {
    Node& node;
    WholeFileLocks& state;
    File& file;
    bool waiting = false;

    ~Lease() {
        WholeFileLocks* retired;
        {
            LockedIrq guard(shard(node));
            if (waiting) {
                --file.flock_waiters;
                --state.waiters;
            }
            --state.users;
            retired = detach_idle(node, state);
        }
        destroy(retired);
    }
};

bool unlock(File& file, WholeFileLocks& state) {
    bool available = false;
    if (file.flock_mode == TU_LOCK_SH)
        available = --state.readers == 0;
    else if (file.flock_mode == TU_LOCK_EX) {
        state.writer = false;
        available = true;
    }
    file.flock_mode = 0;
    return available;
}

void notify(WholeFileLocks& state) {
    if (!state.waiters)
        return;
    __atomic_add_fetch(&state.revision, uint64_t(1), __ATOMIC_RELEASE);
    state.changed.wake_all();
}

long authorize(Files& files, int fd, const File& file) {
    const auto* entry = files.lookup(fd);
    if (!entry || entry->file != &file)
        return -TU_EBADF;
    return entry->rights & TU_RIGHT_LOCK ? 0 : -TU_EPERM;
}

}

long whole_file_lock(Files& files, int fd, File& file, unsigned operation) {
    const auto mode = operation & ~TU_LOCK_NB;
    if (mode != TU_LOCK_SH && mode != TU_LOCK_EX && mode != TU_LOCK_UN)
        return -TU_EINVAL;
    if (!file.node || ((file.node->mode & TU_S_IFMT) != TU_S_IFREG && !directory(*file.node)))
        return -TU_EINVAL;
    {
        LockedIrq descriptors(files.lock);
        if (const auto error = authorize(files, fd, file))
            return error;
        // At least this slot exists until we publish the last-slot hook.
        __atomic_store_n(&file.flock_participating, true, __ATOMIC_RELEASE);
    }
    auto& node = *file.node;
    auto* state = take(node, mode != TU_LOCK_UN);
    if (!state)
        return mode == TU_LOCK_UN ? 0 : -TU_ENOLCK;
    Lease lease{node, *state, file};

    for (;;) {
        uint64_t observed;
        {
            // Check the same slot and attenuated rights before publishing any
            // grant. A remote last-slot close cannot race this live slot.
            LockedIrq descriptors(files.lock);
            if (const auto error = authorize(files, fd, file))
                return error;
            LockedIrq inode(shard(node));
            if (mode != TU_LOCK_UN && !file.flock_attached) {
                file.flock_attached = true;
                ++state->descriptions;
            }
            if (file.flock_mode == mode)
                return 0;
            const auto previous = file.flock_mode;
            const bool available = unlock(file, *state);
            if (mode == TU_LOCK_UN) {
                if (available)
                    notify(*state);
                return 0;
            }
            if (!state->writer && (mode == TU_LOCK_SH || !state->readers)) {
                file.flock_mode = mode;
                if (mode == TU_LOCK_SH)
                    ++state->readers;
                else
                    state->writer = true;
                if (previous == TU_LOCK_EX)
                    notify(*state); // A downgrade may admit parked readers.
                return 0;
            }
            // A blocked conversion gives up the old mode. Otherwise two
            // shared owners could both wait forever to promote to exclusive.
            if (available)
                notify(*state);
            if (operation & TU_LOCK_NB)
                return -TU_EAGAIN;
            if (!lease.waiting) {
                ++file.flock_waiters;
                ++state->waiters;
                lease.waiting = true;
            }
            observed = __atomic_load_n(&state->revision, __ATOMIC_RELAXED);
        }

        struct Pending {
            WholeFileLocks& state;
            File& file;
            uint64_t revision;
        } pending{*state, file, observed};

        user::InterruptWait registration(state->changed);
        const auto result = state->changed.wait(
            [](void* context) {
                const auto& wait = *static_cast<Pending*>(context);
                return wait.file.closing() ||
                       __atomic_load_n(&wait.state.revision, __ATOMIC_ACQUIRE) != wait.revision;
            },
            &pending, UINT64_MAX, true);
        if (result != thread::WaitResult::ready)
            return -TU_EINTR;
    }
}

void whole_file_lock_close(File& file) {
    auto& node = *file.node;
    WholeFileLocks* retired = nullptr;
    {
        LockedIrq guard(shard(node));
        if (auto* state = node.whole_file_locks) {
            if (unlock(file, *state) || file.flock_waiters)
                notify(*state); // This description's blocked calls must observe the close as well.
            if (file.flock_attached) {
                file.flock_attached = false;
                --state->descriptions;
            }
            retired = detach_idle(node, *state);
        }
    }
    destroy(retired);
}

}
