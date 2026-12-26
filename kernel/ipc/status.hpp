// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors
#pragma once

#include "../proc/user_internal.hpp"
#include <tunix/sysv.h>

namespace kernel::ipc {
// Linux x86-64 IPC_64 uses a key before the common permission fields,
// additional padding for semaphores and a different ordering of counters.
// The namespace owns object IDs. No internal generation or reserved storage
// is exposed. All conversions happen outside the registry and object locks.
namespace wire {
struct Permission {
    int32_t key;
    tunix_ipc_perm fields;
    uint64_t reserved[3];
};

struct Memory {
    Permission perm;
    uint64_t bytes;
    int64_t attach, detach, change;
    int32_t creator, last;
    uint64_t attachments, reserved[2];
};

struct Queue {
    Permission perm;
    int64_t send, receive, change;
    uint64_t bytes, count, limit;
    int32_t sender, receiver;
    uint64_t reserved[2];
};

struct Semaphores {
    Permission perm;
    int64_t operation, pad1, change, pad2;
    uint64_t count, reserved[2];
};

static_assert(sizeof(Memory) == 112 && sizeof(Queue) == 120 && sizeof(Semaphores) == 104);

inline Memory encode(const tunix_shmid_ds& s, int key) {
    return {{key, s.shm_perm, {}},
            s.shm_segsz,
            s.shm_atime,
            s.shm_dtime,
            s.shm_ctime,
            s.shm_cpid,
            s.shm_lpid,
            s.shm_nattch,
            {}};
}

inline Queue encode(const tunix_msqid_ds& s, int key) {
    return {{key, s.msg_perm, {}}, s.msg_stime, s.msg_rtime, s.msg_ctime, s.msg_cbytes, s.msg_qnum,
            s.msg_qbytes,          s.msg_lspid, s.msg_lrpid, {}};
}

inline Semaphores encode(const tunix_semid_ds& s, int key) {
    return {{key, s.sem_perm, {}}, s.sem_otime, 0, s.sem_ctime, 0, s.sem_nsems, {}};
}

// Decode only inputs that IPC_SET accepts. The native backend validates
// membership, resource limits and ownership regardless of wire format.
inline void decode(tunix_shmid_ds& s, const Memory& in) {
    s.shm_perm = in.perm.fields;
}

inline void decode(tunix_msqid_ds& s, const Queue& in) {
    s.msg_perm = in.perm.fields;
    s.msg_qbytes = in.limit;
}

inline void decode(tunix_semid_ds& s, const Semaphores& in) {
    s.sem_perm = in.perm.fields;
}
} // namespace wire

template <class Status> bool read_status(user::Space& space, uintptr_t address, Status& status) {
    if (space.abi != user::ExecutionAbi::linux_x86_64)
        return user::copy_from(space, &status, address, sizeof(status));
    decltype(wire::encode(status, 0)) in;
    if (!user::copy_from(space, &in, address, sizeof(in)))
        return false;
    wire::decode(status, in);
    return true;
}

template <class Status>
bool write_status(user::Space& space, uintptr_t address, const Status& status, int key) {
    if (space.abi != user::ExecutionAbi::linux_x86_64)
        return user::copy_to(space, address, &status, sizeof(status));
    const auto out = wire::encode(status, key);
    return user::copy_to(space, address, &out, sizeof(out));
}
} // namespace kernel::ipc
