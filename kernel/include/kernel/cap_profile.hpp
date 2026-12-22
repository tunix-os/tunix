// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <tunix/cap_profile.h>
#include <kernel/credentials.hpp>
#include <kernel/vfs_image.hpp>

namespace kernel::user {
struct Process;
struct Space;
}

namespace kernel::cap_profile {
/** Registry and address spaces each own a reference. The manifest and payload
 * are immutable after publication; withdrawal only sets revoked. A running
 * caller may borrow its space's reference while checking one operation. */
struct Generation {
    tunix_cap_generation spec{};
    unsigned references = 1;
    bool revoked = false;
    Generation* next = nullptr;

    const uint8_t* hashes() const {
        return reinterpret_cast<const uint8_t*>(this + 1);
    }

    const char* arguments() const {
        return reinterpret_cast<const char*>(hashes() + spec.member_count * 32);
    }

    bool admits(uint32_t effective_uid) const {
        return effective_uid == spec.run_uid && !__atomic_load_n(&revoked, __ATOMIC_ACQUIRE);
    }

    long check(const vfs::Image&, bool entry = false) const;
};

/** Owned by one address space and serialized by its process image gate.
 * A pending listener fork can enter exactly the pinned monitor generation.
 * A consumed account decision keeps identity.process set to reject replay. */
struct RemoteSession {
    Generation *listener, *monitor;
    bool entered = false, admitted = false;
    uint64_t expires = 0;
    security::Credentials approved;
    char login_name[33]{};
};

void release_remote(RemoteSession*);
long prepare_remote_fork(user::Process&, user::Process&, unsigned);
long consume_remote_session(user::Space&);
long admit_remote(user::Process&, uintptr_t, bool vector);
void release(Generation*);
Generation* lookup(const char* name);
long publish(user::Process&, uintptr_t user_spec);
long disable(const char* name);
bool boot_view(user::Process&);
}
