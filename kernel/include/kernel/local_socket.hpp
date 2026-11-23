#pragma once
#include <stdint.h>
#include <stddef.h>

namespace kernel::vfs { struct File; }

/** Pathname AF_UNIX sockets. VFS owns naming and permission checks. Endpoint
 * state owns connections, queues and waiters independently of the namespace.
 * @see docs/ipc.md
 */
namespace kernel::local_socket {
long create(int type, int protocol);
/// Classify an already pinned description. Operations recheck the requested FD rights.
bool matches(const vfs::File&);
long address(int fd, unsigned operation, uintptr_t address, uintptr_t length);
long listen(int fd, int backlog);
long accept(int fd, uintptr_t address, uintptr_t length, unsigned flags);
long option(int fd, int level, int option, uintptr_t value, uintptr_t length, bool set);
long shutdown(int fd, int how);
long buffer(int fd, uintptr_t address, size_t size, unsigned flags, bool send,
            uintptr_t peer, uintptr_t peer_length);
long message(int fd, uintptr_t address, unsigned flags, bool send);
}
