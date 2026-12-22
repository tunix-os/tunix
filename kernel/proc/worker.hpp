#pragma once
#include <kernel/ipc_namespace.hpp>
#include <kernel/task_resources.hpp>
#include <kernel/vfs.hpp>
#include <tunix/confinement.h>
#include <tunix/fs_info.h>

namespace kernel::user {
struct Process;

namespace confinement {
struct Sources;

/// One isolated worker and all its ordinary forks. Kernel references to a
/// zombie keep the identity, never its library leases or namespace alive.
struct Domain {
    task_resource::Ticket charge;
    unsigned references = 1;
    unsigned members = 1;
    ObjectIndex processes; ///< Protected by the process relationship lock.
    ipc::Namespace names;
    char hostname[sizeof(tunix_utsname::nodename)]{}; ///< Immutable, empty uses the system node.
    Sources* sources = nullptr;
};

long create(Process& parent, const tunix_worker&, Domain*&);
void retain(Domain&);
void leave(Domain&); ///< Last live member unlinks IPC names and releases library sources.
void put(Domain&);   ///< Release the identity after registry and observation pins retire.
long library(Process&, const char* path);
bool admitted(const Process&, const vfs::File&);
long private_filesystem(Process&, Process& parent, int source);
int32_t parent_id(Process&);
}
}
