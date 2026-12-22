// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#include <kernel/cap_profile.hpp>
#include <kernel/clock.hpp>
#include <kernel/heap.hpp>
#include <kernel/ipc.hpp>
#include "../proc/user_internal.hpp"
#include <new>

namespace kernel::cap_profile {
namespace {
bool live(const Generation& generation) {
    return !__atomic_load_n(&generation.revoked, __ATOMIC_ACQUIRE);
}

bool authorized(const user::Space& space) {
    const auto* state = space.remote_session;
    return state && state->entered && state->monitor == space.cap_generation &&
           live(*state->monitor) && live(*state->listener) && state->expires &&
           clock::now() < state->expires && space.cap_accounts == ipc::account_incarnation();
}
}

long consume_remote_session(user::Space& space) {
    // Recheck after fallible child setup under the monitor's image lock.
    if (!authorized(space))
        return -TU_ESTALE;
    space.remote_session->expires = 0;
    space.remote_session->approved.clear_groups();
    return 0;
}

void release_remote(RemoteSession* state) {
    if (!state)
        return;
    release(state->listener);
    release(state->monitor);
    state->~RemoteSession();
    memory::deallocate(state);
}

// Called under the parent's image gate before task admission so the target UID pays its task charge.
// Plain fork and CLONE_VM cannot copy this state or redeem the decision.
long prepare_remote_fork(user::Process& parent, user::Process& child, unsigned operation) {
    const auto uid = user::credentials(parent).user.effective;
    auto* generation = parent.space->cap_generation;
    if (!generation || !uid || !generation->admits(uid) || parent.no_new_privileges ||
        user::capability_mode(parent) || !boot_view(parent))
        return -TU_EPERM;
    if (operation == TU_CAP_FORK_MONITOR) {
        if (!(generation->spec.service_flags & TU_CAP_SESSION_LISTENER))
            return -TU_EPERM;
        // Pair the approved listener with its own NAME-session generation.
        // A caller cannot nominate a different privileged executable.
        char name[sizeof(generation->spec.name)];
        size_t length = 0;
        while (generation->spec.name[length])
            ++length;
        if (length + sizeof("-session") > sizeof(name))
            return -TU_EINVAL;
        __builtin_memcpy(name, generation->spec.name, length);
        __builtin_memcpy(name + length, "-session", sizeof("-session"));
        auto* monitor = lookup(name);
        if (!monitor || !(monitor->spec.service_flags & TU_CAP_SESSION_MONITOR) ||
            monitor->spec.launcher_uid != uid || !monitor->spec.run_uid) {
            release(monitor);
            return -TU_EPERM;
        }
        auto* storage = memory::allocate(sizeof(RemoteSession), alignof(RemoteSession));
        if (!storage) {
            release(monitor);
            return -TU_ENOMEM;
        }
        __atomic_add_fetch(&generation->references, 1u, __ATOMIC_RELAXED);
        child.space->remote_session =
            new (storage) RemoteSession{.listener = generation, .monitor = monitor, .approved = {}};
        return 0;
    }
    auto* state = parent.space->remote_session;
    if (operation != TU_CAP_FORK_SESSION || !authorized(*parent.space))
        return -TU_EPERM;
    LockedIrq guard(child.authority_lock);
    child.capabilities = 0;
    child.credentials = state->approved;
    child.login = {};
    child.login.version = TUNIX_LOGIN_VERSION;
    child.login.size = sizeof(child.login);
    child.login.uid = state->approved.user.effective;
    child.login.identity = child.incarnation;
    __builtin_memcpy(child.login.name, state->login_name, sizeof(state->login_name));
    return 0;
}

long admit_remote(user::Process& issuer, uintptr_t address, bool vector) {
    if (user::active_service_role(issuer) != service_image::Role::users)
        return -TU_EPERM;
    tunix_remote_identity_vector id{};
    tunix_remote_identity inline_id{};
    if (vector) {
        if (!user::copy_from(*issuer.space, &id, address, sizeof(id)))
            return -TU_EFAULT;
        if (id.version != 1 || id.size != sizeof(id))
            return -TU_EINVAL;
        for (auto byte : id.reserved)
            if (byte)
                return -TU_EINVAL;
    } else {
        if (!user::copy_from(*issuer.space, &inline_id, address, sizeof(inline_id)))
            return -TU_EFAULT;
        static_assert(sizeof(inline_id.groups) / sizeof(*inline_id.groups) <=
                      security::inline_groups);
        if (inline_id.group_count > sizeof(inline_id.groups) / sizeof(*inline_id.groups))
            return -TU_EINVAL;
        id.process = inline_id.process;
        id.image = inline_id.image;
        id.pid = inline_id.pid;
        id.uid = inline_id.uid;
        id.gid = inline_id.gid;
        id.group_count = inline_id.group_count;
        __builtin_memcpy(id.name, inline_id.name, sizeof(id.name));
    }
    if (id.pid <= 0 || !id.process || !id.image || !id.uid || id.uid == UINT32_MAX ||
        id.gid == UINT32_MAX || !id.name[0] || id.name[sizeof(id.name) - 1])
        return -TU_EINVAL;
    security::Credentials approved;
    approved.user = {id.uid, id.uid, id.uid};
    approved.group = {id.gid, id.gid, id.gid};
    if (vector) {
        if (const auto error =
                user::prepare_supplementary_groups(issuer, id.group_count, id.groups, approved))
            return error;
    } else {
        for (unsigned i = 0; i < id.group_count; ++i)
            if (inline_id.groups[i] == UINT32_MAX)
                return -TU_EINVAL;
        approved.group_count = id.group_count;
        __builtin_memcpy(approved.groups, inline_id.groups, id.group_count * sizeof(uint32_t));
    }
    auto* peer = user::lookup(id.pid);
    if (!peer)
        return -TU_ESRCH;
    long result = -TU_ESTALE;
    // Never wait on another process's exec lock while the provider serializes
    // an account revision. A contended or replaced monitor must reauthenticate.
    if (peer->incarnation == id.process && peer->image_lock.try_lock()) {
        auto* state = peer->space ? peer->space->remote_session : nullptr;
        if (state && state->entered && !state->admitted && peer->image_epoch == id.image &&
            peer->space->cap_accounts == issuer.incarnation && live(*state->listener) &&
            state->monitor->admits(user::credentials(*peer).user.effective)) {
            state->approved = approved;
            __builtin_memcpy(state->login_name, id.name, sizeof(id.name));
            state->admitted = true;
            state->expires = clock::now() + 30000000000ull;
            result = 0;
        }
        peer->image_lock.unlock();
    }
    user::put(*peer);
    return result;
}
}
