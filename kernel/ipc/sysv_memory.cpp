// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include "funded.hpp"
#include <kernel/ipc_namespace.hpp>
#include <kernel/ipc.hpp>
#include <kernel/heap.hpp>
#include <kernel/object_index.hpp>
#include <kernel/tuning.hpp>
#include <kernel/memory.hpp>
#include <kernel/debug.hpp>
#include "../proc/user_internal.hpp"
#include <tunix/sysv.h>
#include <new>

namespace kernel::ipc {
namespace {
struct Segment {
    ObjectNode id_index, key_index;
    SystemVNames* owner = nullptr; ///< Valid while listed, under the segment lock.
    unsigned references = 1;
    int id, key, creator, last;
    tunix_ipc_perm permission;
    user::SharedObject* object;
    SpinLock lock;
    unsigned attachments = 0;
    size_t pages = 0;
    bool removed = false, listed = false;
};

SystemVNames& registry() {
    return current_namespace().segments;
}

SpinLock admission;
size_t registered;
size_t registered_pages = 0;

void put(Segment& segment) {
    if (__atomic_sub_fetch(&segment.references, 1u, __ATOMIC_ACQ_REL))
        return;
    user::release_shared(*segment.object);
    ipc::funded::deallocate(&segment);
}

struct Lease {
    Segment* segment = nullptr;

    explicit Lease(int id) {
        if (id <= 0)
            return;
        LockedIrq guard(registry().lock);
        if (auto* node = registry().ids.find(unsigned(id))) {
            segment = static_cast<Segment*>(node->object);
            __atomic_add_fetch(&segment->references, 1u, __ATOMIC_RELAXED);
        }
    }

    ~Lease() {
        if (segment)
            put(*segment);
    }
};

// Caller holds the segment lock. Registry readers never hold it while
// acquiring a segment lock. Each listed ID owns one reference.
bool retire(Segment& segment, bool mark_removed = false, bool leaving = false) {
    if ((!mark_removed && (!segment.removed || segment.attachments)) || !segment.listed)
        return false;
    auto& names = *segment.owner;
    LockedIrq guard(names.lock);
    if (mark_removed && !segment.removed) {
        if (segment.key != TU_IPC_PRIVATE && !names.keys.remove(segment.key_index))
            debug::panic("sysv-shm", "missing live key");
        segment.removed = true;
    }
    if (segment.attachments && !leaving)
        return false;
    if (!names.ids.remove(segment.id_index))
        debug::panic("sysv-shm", "missing registered ID");
    segment.listed = false;
    segment.owner = nullptr;
    LockedIrq accounting(admission);
    --registered;
    registered_pages -= segment.pages;
    return true;
}

// Retain under the registry lock before a concurrent IPC_RMID can unlink it.
Segment* find_key(int key) {
    if (key == TU_IPC_PRIVATE)
        return nullptr;
    auto* node = registry().keys.find(uint32_t(key));
    if (!node)
        return nullptr;
    auto* segment = static_cast<Segment*>(node->object);
    __atomic_add_fetch(&segment->references, 1u, __ATOMIC_RELAXED);
    return segment;
}

void retain_attachment(void* context) {
    auto& segment = *static_cast<Segment*>(context);
    __atomic_add_fetch(&segment.references, 1u, __ATOMIC_RELAXED);
    LockedIrq guard(segment.lock);
    ++segment.attachments;
}

void release_attachment(void* context) {
    auto& segment = *static_cast<Segment*>(context);
    bool retired;
    {
        LockedIrq guard(segment.lock);
        --segment.attachments;
        retired = retire(segment);
    }
    if (retired)
        put(segment);
    put(segment);
}

bool allowed(const Segment& segment, const security::Credentials& credentials, unsigned mode) {
    return credentials.allows(segment.permission.mode, segment.permission.uid,
                              segment.permission.gid, mode);
}

long observe(Segment& segment, const security::Credentials& credentials, size_t bytes,
             unsigned flags) {
    LockedIrq guard(segment.lock);
    if ((flags & (TU_IPC_CREAT | TU_IPC_EXCL)) == (TU_IPC_CREAT | TU_IPC_EXCL))
        return -TU_EEXIST;
    if (segment.removed)
        return -TU_EIDRM;
    if (bytes > user::shared_size(*segment.object))
        return -TU_EINVAL;
    if (!allowed(segment, credentials, ((flags >> 6) | (flags >> 3) | flags) & 6))
        return -TU_EACCES;
    return segment.id;
}
}

long sysv_memory_get(int key, size_t bytes, unsigned flags) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    if (flags & ~(0777u | TU_IPC_CREAT | TU_IPC_EXCL))
        return -TU_EINVAL;
    const auto credentials = user::credentials(process);
    Segment* found;
    {
        LockedIrq guard(registry().lock);
        found = find_key(key);
    }
    if (found) {
        const auto result = observe(*found, credentials, bytes, flags);
        put(*found);
        return result;
    }
    if (key != TU_IPC_PRIVATE && !(flags & TU_IPC_CREAT))
        return -TU_ENOENT;
    if (!bytes || bytes > INT64_MAX || bytes > tuning::get(tuning::sysv_shmmax))
        return -TU_EINVAL;
    const auto pages = (bytes + memory::page_size - 1) / memory::page_size;

    long result = -TU_ENOMEM;
    Segment* candidate = nullptr;
    if (auto* storage = ipc::funded::allocate(sizeof(Segment), alignof(Segment))) {
        candidate = new (storage) Segment{};
        candidate->object = user::create_shared(bytes, credentials.user.real, result, true);
        if (!candidate->object) {
            ipc::funded::deallocate(candidate);
            candidate = nullptr;
        }
    }
    {
        LockedIrq guard(registry().lock);
        found = find_key(key); // Another creator may have published during preparation.
        if (!found && candidate) {
            LockedIrq accounting(admission);
            const auto limit = tuning::get(tuning::sysv_shmall);
            if (bytes > tuning::get(tuning::sysv_shmmax)) {
                result = -TU_EINVAL;
            } else if (registry().next_id != INT32_MAX &&
                       registered < tuning::get(tuning::sysv_shmmni) && registered_pages <= limit &&
                       pages <= limit - registered_pages) {
                ++registered;
                registered_pages += pages;
                candidate->owner = &registry();
                candidate->pages = pages;
                candidate->id = registry().next_id++;
                candidate->key = key;
                candidate->creator = candidate->last = process.pid;
                candidate->permission = {credentials.user.effective, credentials.group.effective,
                                         credentials.user.effective, credentials.group.effective,
                                         flags & 0777};
                candidate->listed = true;
                if (!registry().ids.insert(candidate->id_index, unsigned(candidate->id),
                                           candidate) ||
                    (key != TU_IPC_PRIVATE &&
                     !registry().keys.insert(candidate->key_index, uint32_t(key), candidate)))
                    debug::panic("sysv-shm", "duplicate segment registration");
                return candidate->id;
            } else {
                result = -TU_ENOSPC;
            }
        }
    }
    if (candidate)
        put(*candidate);
    if (found)
        result = observe(*found, credentials, bytes, flags);
    if (found)
        put(*found);
    return result;
}

long sysv_memory_attach(int id, uintptr_t address, unsigned flags) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    if (flags & ~(TU_SHM_RDONLY | TU_SHM_RND))
        return -TU_EINVAL;
    if (address && address < user::bottom)
        return -TU_EINVAL;
    if (flags & TU_SHM_RND)
        address &= ~uintptr_t(4095);
    else if (address & 4095)
        return -TU_EINVAL;
    Lease lease(id);
    if (!lease.segment)
        return -TU_EINVAL;
    auto& segment = *lease.segment;
    const auto credentials = user::credentials(process);
    {
        LockedIrq guard(segment.lock);
        if (segment.removed)
            return -TU_EIDRM;
        if (!allowed(segment, credentials, flags & TU_SHM_RDONLY ? 4 : 6))
            return -TU_EACCES;
    }
    const unsigned permissions =
        user::read | ((flags & TU_SHM_RDONLY) ? 0u : unsigned(user::write));
    user::SharedAttachment attachment{&segment, 0, 0, retain_attachment, release_attachment};
    const auto result =
        user::map_shared(*process.space, address, user::shared_size(*segment.object), permissions,
                         *segment.object, 0, permissions, &attachment);
    if (result >= 0) {
        LockedIrq guard(segment.lock);
        segment.last = process.pid;
    }
    return result;
}

long sysv_memory_control(int id, int command, uintptr_t address) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    Lease lease(id);
    if (!lease.segment)
        return -TU_EINVAL;
    auto& segment = *lease.segment;
    const auto credentials = user::credentials(process);
    tunix_shmid_ds status{};
    if (command == TU_IPC_SET && !user::copy_from(*process.space, &status, address, sizeof(status)))
        return -TU_EFAULT;
    bool retired = false;
    {
        LockedIrq guard(segment.lock);
        if (command == TU_IPC_STAT) {
            if (!allowed(segment, credentials, 4))
                return -TU_EACCES;
            status.shm_perm = segment.permission;
            if (segment.removed)
                status.shm_perm.mode |= TU_SHM_DEST;
            status.shm_segsz = user::shared_size(*segment.object);
            status.shm_nattch = segment.attachments;
            status.shm_cpid = segment.creator;
            status.shm_lpid = segment.last;
        } else if (command == TU_IPC_SET || command == TU_IPC_RMID) {
            if (credentials.user.effective &&
                credentials.user.effective != segment.permission.uid &&
                credentials.user.effective != segment.permission.cuid)
                return -TU_EPERM;
            if (command == TU_IPC_RMID) {
                retired = retire(segment, true);
            } else {
                if (credentials.user.effective && (status.shm_perm.uid != segment.permission.uid ||
                                                   (status.shm_perm.gid != segment.permission.gid &&
                                                    !credentials.member(status.shm_perm.gid))))
                    return -TU_EPERM;
                segment.permission.uid = status.shm_perm.uid;
                segment.permission.gid = status.shm_perm.gid;
                segment.permission.mode = status.shm_perm.mode & 0777;
            }
        } else
            return -TU_EINVAL;
    }
    if (retired)
        put(segment);
    if (command == TU_IPC_STAT && !user::copy_to(*process.space, address, &status, sizeof(status)))
        return -TU_EFAULT;
    return 0;
}

void retire_sysv_memory(Namespace& names) {
    // A deferred VM release can still drop the last attachment. Pin under
    // the registry lock, then remove under segment -> registry as usual.
    for (;;) {
        Segment* segment;
        {
            LockedIrq guard(names.segments.lock);
            auto* node = names.segments.ids.lower_bound(0);
            if (!node)
                break;
            segment = static_cast<Segment*>(node->object);
            __atomic_add_fetch(&segment->references, 1u, __ATOMIC_RELAXED);
        }
        bool removed;
        {
            LockedIrq guard(segment->lock);
            removed = retire(*segment, true, true);
        }
        if (removed)
            put(*segment);
        put(*segment);
    }
}
}
