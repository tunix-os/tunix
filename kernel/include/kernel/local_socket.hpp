// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <stdint.h>
#include <stddef.h>

struct tunix_login_peer;

namespace kernel::vfs {
struct File;
}

/** Pathname AF_UNIX sockets. VFS owns naming and permission checks. Endpoint
 * state owns connections, queues and waiters independently of the namespace.
 * @see docs/ipc.md
 */
namespace kernel::local_socket {
long create(int type, int protocol);
/// Classify an already pinned description. Operations recheck the requested FD rights.
bool matches(const vfs::File&);
/// Permit explicit delegation of a connected client, never a named
/// listener, a server's accepted peer or a mutable datagram destination.
/// Caller holds a descriptor reference and may hold the file-table lock.
bool worker_client(const vfs::File&);
long address(int fd, unsigned operation, uintptr_t address, uintptr_t length);
long listen(int fd, int backlog);
long accept(int fd, uintptr_t address, uintptr_t length, unsigned flags);
long option(int fd, int level, int option, uintptr_t value, uintptr_t length, bool set);
/** Immutable connecting principal on an accepted local packet transport.
 * Used only during signed display-policy admission. */
vfs::File* pin_login_connection(int fd, tunix_login_peer&);
/// Return the connecting process and image on an accepted AF_UNIX stream.
long stream_peer(int fd, tunix_login_peer&, uint64_t& image);
long shutdown(int fd, int how);
long buffer(int fd, uintptr_t address, size_t size, unsigned flags, bool send, uintptr_t peer,
            uintptr_t peer_length);
long message(int fd, uintptr_t address, unsigned flags, bool send);
}
