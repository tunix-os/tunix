#include <kernel/ipc.hpp>
#include <kernel/heap.hpp>
#include "../proc/user_internal.hpp"
#include <tunix/sysv.h>
#include <new>

namespace kernel::ipc {
namespace {
struct Segment {
    unsigned references = 1;
    int id, key, creator, last;
    tunix_ipc_perm permission;
    user::SharedObject* object;
    SpinLock lock;
    unsigned attachments = 0;
    bool removed = false, listed = false;
};

SpinLock registry_lock;
Segment* segments[64];
int next_id = 1;

void put(Segment& segment) {
    if (__atomic_sub_fetch(&segment.references, 1u, __ATOMIC_ACQ_REL))
        return;
    user::release_shared(*segment.object);
    memory::deallocate(&segment);
}

struct Lease {
    Segment* segment = nullptr;

    explicit Lease(int id) {
        LockedIrq guard(registry_lock);
        for (auto* entry : segments)
            if (entry && entry->id == id) {
                segment = entry;
                __atomic_add_fetch(&segment->references, 1u, __ATOMIC_RELAXED);
                break;
            }
    }

    ~Lease() {
        if (segment)
            put(*segment);
    }
};

// Caller holds the segment lock. Registry lookup never holds that lock while
// acquiring a segment lock. Removal only drops its owning reference afterward.
bool retire(Segment& segment) {
    if (!segment.removed || segment.attachments || !segment.listed)
        return false;
    LockedIrq guard(registry_lock);
    for (auto& entry : segments)
        if (entry == &segment)
            entry = nullptr;
    segment.listed = false;
    return true;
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
}

long sysv_memory_get(int key, size_t bytes, unsigned flags) {
    auto& process = *user::current_task()->process;
    if (user::capability_mode(process))
        return -TU_EPERM;
    if ((flags & ~(0777u | TU_IPC_CREAT | TU_IPC_EXCL)) || bytes > 16 * 1024 * 1024)
        return -TU_EINVAL;
    const auto credentials = user::credentials(process);
    Segment* candidate = nullptr;
    long creation_error = -TU_ENOENT;
    if (key == TU_IPC_PRIVATE || (flags & TU_IPC_CREAT)) {
        creation_error = -TU_EINVAL;
        if (bytes) {
            auto* storage = memory::allocate(sizeof(Segment), alignof(Segment));
            creation_error = -TU_ENOMEM;
            if (storage) {
                candidate = new (storage) Segment{};
                candidate->object =
                    user::create_shared(bytes, credentials.user.real, creation_error, 16, true);
                if (!candidate->object) {
                    memory::deallocate(candidate);
                    candidate = nullptr;
                }
            }
        }
    }
    Segment* found = nullptr;
    long result = creation_error;
    {
        LockedIrq guard(registry_lock);
        unsigned empty = 64;
        for (unsigned i = 0; i < 64; ++i) {
            if (!segments[i])
                empty = i;
            else if (key != TU_IPC_PRIVATE && segments[i]->key == key &&
                     !__atomic_load_n(&segments[i]->removed, __ATOMIC_ACQUIRE)) {
                found = segments[i];
                __atomic_add_fetch(&found->references, 1u, __ATOMIC_RELAXED);
                break;
            }
        }
        if (!found && candidate) {
            if (empty == 64 || next_id == INT32_MAX)
                result = -TU_ENOSPC;
            else {
                candidate->id = next_id++;
                candidate->key = key;
                candidate->creator = candidate->last = process.pid;
                candidate->permission = {credentials.user.effective, credentials.group.effective,
                                         credentials.user.effective, credentials.group.effective,
                                         flags & 0777};
                candidate->listed = true;
                segments[empty] = candidate;
                result = candidate->id;
                candidate = nullptr;
            }
        }
    }
    if (candidate)
        put(*candidate);
    if (found) {
        {
            LockedIrq guard(found->lock);
            if ((flags & (TU_IPC_CREAT | TU_IPC_EXCL)) == (TU_IPC_CREAT | TU_IPC_EXCL))
                result = -TU_EEXIST;
            else if (found->removed)
                result = -TU_EIDRM;
            else if (bytes > user::shared_size(*found->object))
                result = -TU_EINVAL;
            else if (!allowed(*found, credentials, ((flags >> 6) | (flags >> 3) | flags) & 6))
                result = -TU_EACCES;
            else
                result = found->id;
        }
        put(*found);
    }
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
                __atomic_store_n(&segment.removed, true, __ATOMIC_RELEASE);
                retired = retire(segment);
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
}
