// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/ipc_namespace.hpp>
#include <kernel/task_resources.hpp>
#include <kernel/vfs.hpp>
#include <tunix/confinement.h>
#include <tunix/fs_info.h>

namespace kernel::user {
struct Process;
struct FsContext;

namespace confinement {
struct Sources;

// The same rights stripped from a read-only ambient open can be absent
// when that directory is used as a new read-only root in a nested launch.
constexpr uint64_t path_mutations = TU_RIGHT_WRITE | TU_RIGHT_MAP_WRITE | TU_RIGHT_METADATA |
                                    TU_RIGHT_CREATE | TU_RIGHT_UNLINK | TU_RIGHT_LINK |
                                    TU_RIGHT_RENAME;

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
    bool qualified = false; ///< True only for a measured, restricted Linux dependency set.
    uint64_t terminal = 0;  ///< Non-recycled PTY identity. Zero permits observation only.
};

/// Boot-view machine administrator only. Affects future launches.
long qualification_control(Process&, uintptr_t digest, bool withdraw);
long create(Process& parent, const tunix_linux_worker&, Domain*&, const vfs::Image&,
            const vfs::Image&, const char*& name);
/// Lookup a retained program and its interpreter. No script or VFS fallback.
long executable(Process&, const char* path, vfs::Image&, const vfs::Image*&, const char*& name);
void retain(Domain&);
void leave(Domain&); ///< Last live member unlinks IPC names and releases library sources.
void put(Domain&);   ///< Release the identity after registry and observation pins retire.
long library(Process&, const char* path);
/// Look up a delegated AF_UNIX destination. Returns a pinned inode, never
/// a server connection. Normal connect checks still apply to the caller.
bool socket_target(const Process&, const char* name, vfs::Path& result);
bool admitted(const Process&, const vfs::File&, const char** label = nullptr);
/// Publish a caller-relative, read-only /proc/self before starting the worker.
long mount_self(FsContext& context, const security::Credentials& credentials);
long private_filesystem(Process&, Process& parent, const tunix_linux_worker&);
int32_t parent_id(Process&);
}
}
