// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/ipc.hpp>
#include <tunix/service_io.h>

namespace kernel::ipc::render_queues {
struct Pair;

/** Anchored in the authenticated packet transport. The lock guards only
 * publication, poll snapshots and invalidation. A descriptor reference
 * pins the port and its event sources. Never wait or allocate under it. */
struct Port {
    SpinLock lock;
    Pair* pair{};
    bool revoked{};

    unsigned ready(unsigned side);
    void revoke();
};

/// Resolve the actual process image and the opposite poll source on a pinned FD.
Port* resolve(user::Process&, vfs::File&, unsigned& side, PollSource*& peer);
long control(user::Process&, unsigned, const tunix_service_binding&, uintptr_t);
long kick(user::Process&, uint64_t);
void retire(user::Process&);
void retire(vfs::Files&, int descriptor);
}
