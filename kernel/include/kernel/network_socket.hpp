// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/vfs.hpp>
#include <kernel/service_bindings.hpp>

namespace kernel::user {
struct Process;
}

/** Kernel-owned socket descriptions, copied RPC and process-bound mapping admission. The provider owns
 * UDP/TCP protocol state, not FD rights, caller credentials or process selection.
 * See docs/network-udp.md and docs/network-tcp.md for offer, retirement and weak-context contracts. */
namespace kernel::network_socket {
extern service_binding::Pool bindings;
/** Role-gated provider operations or capability-selected context entry. Entry
 * and provider enrollment require the caller's process image gate. Other calls
 * may sleep; no descriptor/table/topology lock may be held across them. */
long control(unsigned command, uintptr_t message, uint64_t scope);

/** Revoke on image/role loss before process backing can be reclaimed. Marks all
 * matching descriptions failed and wakes waiters; never retargets a new role. */
void retire(user::Process&);

/// Copied requests awaiting a reply or retirement.
uint64_t pending_requests();

/// Allocate a bounded Internet endpoint; publish its FD before committing CREATE.
long create(int domain, int type, int protocol);
/// Configure the bounded listener backlog through the pinned socket authority.
long listen(int descriptor, int backlog);
/// Reserve/copy/publish/commit an accepted child; failed preparation cancels its offer.
long accept(int descriptor, uintptr_t address, uintptr_t length, unsigned flags);

/// Classification only; dispatch entry points independently pin/check FD rights.
bool matches(const vfs::File&);

/// Checked sockaddr conversion; no userspace address crosses the service wire.
long address(int descriptor, unsigned operation, uintptr_t address, uintptr_t length);

/// SO_ERROR clearing follows successful copyout. Timeouts remain kernel policy.
long option(int descriptor, int level, int option, uintptr_t value, uintptr_t length, bool set);
long shutdown(int descriptor, int how);

/// Gather/scatter reserves one datagram or stream prefix until all payload/metadata copies finish.
long message(int descriptor, uintptr_t header, unsigned flags, bool send);
long buffer(int descriptor, uintptr_t address, size_t bytes, unsigned flags, bool send,
            uintptr_t peer = 0, uintptr_t peer_length = 0);
}
