// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/vfs_namespace.hpp>
#include <tunix/mount.h>

namespace kernel::vfs {
struct MountNamespace;

/**
 * Trusted kernel API only. No userspace mount/join authority, propagation policy,
 * process switching or implicit import of legacy mounts is granted here.
 * Final release is sleepable thread context, without external topology locks.
 * Every call requires an existing owning namespace reference. Namespace IDs are
 * observations, never join capabilities; identities are never recycled.
 */
long create_mount_namespace(const Path& backing_root, MountNamespace*& result,
                            unsigned restrictions = 0);
void retain(MountNamespace&);
void release(MountNamespace*);
/// Return an observation identity, not a capability authorizing entry.
uint64_t namespace_identity(const MountNamespace&);
/// A watch pins its original namespace. Poll may sample the revision without
/// acquiring the topology lock. Actual rows still require namespace_snapshot().
uint64_t namespace_revision(const MountNamespace&);
ipc::PollSource& namespace_changes(MountNamespace&);
/// Return an owning root path in this exact attachment tree.
Path namespace_root(MountNamespace&);
long namespace_attach(MountNamespace&, const Path& covered, const Path& backing_root, Path& result,
                      unsigned restrictions = 0, const Path& boundary = {});
/// Withdraw an attachment; retained paths continue to pin its old backing.
long namespace_detach(MountNamespace&, const Path& attachment);
/** Normal user unmount: reject cwd/open/mapped paths in every propagated view.
 * IO preparation is the caller's responsibility and runs before this transaction. */
long namespace_unmount(MountNamespace&, const Path& attachment, const Path& boundary);
/// Null rows measure storage; EAGAIN reports the required size if capture outgrows it.
long namespace_snapshot(MountNamespace&, tunix_mount_record*, unsigned capacity, unsigned& count);
/** Synchronize the namespace's writable backings once each. May sleep.
 * Visits backings in stable address order, pinning only the current root.
 * Concurrent mounts are outside the guarantee. Returns the first backend
 * error after attempting all remaining backings. Caller holds no locks. */
long namespace_sync(MountNamespace&);
bool namespace_beneath(MountNamespace&, const Path& boundary, const Path& target);
long namespace_resolve(MountNamespace&, const Path& base, const char*, Path& result,
                       const security::Credentials* = nullptr, bool confined = false,
                       bool follow_final = true);
long namespace_path(MountNamespace&, const Path&, char*, size_t);

/**
 * Irrevocable, allocation-free provider retirement. Backing forbids submounts.
 * Root attachments stay as closed roots; ordinary covers detach from every copy.
 */
void namespace_retire_backing(Mount&);
/// Trusted lookup of a live backing; returns an owning, unscoped root pin.
Path namespace_backing(uint64_t filesystem);
long namespace_isolate(MountNamespace&); // Recursively leave all propagation groups.

enum class MountPropagation { private_mount, shared, slave, shared_slave };
/**
 * Trusted propagation control. Master must be a live attachment with a group
 * and identical backing root. IDs alone never authorize membership changes.
 */
long namespace_propagation(MountNamespace&, const Path&, MountPropagation, const Path& master = {});

/// Workers detach from propagation. A subtree also changes the namespace
/// root to a visible directory and requires cwd to be the very same path.
enum class MountClone { inherit, detached, subtree, readonly_tree };

/// Mount only the kernel's fixed logical devices in an unpublished worker view.
long project_worker_devices(MountNamespace& destination, const Path& target);
Path worker_devices();
/// Caller owns an unpublished worker namespace. Install a fresh memory-backed
/// filesystem at /tmp or the private logical /dev/shm, or return -errno.
long project_scratch(MountNamespace&, const Path& target, const security::Credentials&);
/// Create the unshared root for one private attachment. No inherited paths.
long private_scratch(const security::Credentials&, Path& result);

/// Project one visible directory into a still-private, rooted worker view.
/// Recheck source ancestry and reject nested covers which would be bypassed
/// by a nonrecursive projection. The caller holds both namespace references.
long project_directory(MountNamespace& source, const Path& directory, MountNamespace& destination,
                       const Path& target, bool writable);

/**
 * Outputs must start empty. Failure leaves them empty and source state intact.
 * Capture is coherent; a source edit during preparation yields EAGAIN. Detached
 * or foreign root/cwd paths yield EXDEV; paths are never reconstructed by name.
 * The creating effective UID retains its quota charge until final namespace release.
 */
long clone_mount_namespace(MountNamespace&, const Path& root, const Path& cwd,
                           MountNamespace*& result, Path& new_root, Path& new_cwd,
                           uint32_t creator_uid = 0, MountClone mode = MountClone::inherit);
/// Boot default for the initial user namespace's per-effective-UID limit.
size_t mount_namespace_uid_default();

struct MountNamespaceUsage {
    size_t namespaces, views;
};

MountNamespaceUsage
mount_namespace_usage(); ///< Quiescent accounting; concurrent fields may differ.

/**
 * Boot attachment captured while preparing a namespace. PID 1 starts in the
 * embedded view and may publish a replacement after checking the disk root.
 */
struct BootMount {
    Path root, covered;
};

long boot_mount_snapshot(BootMount*, unsigned capacity, unsigned& count);
long append_legacy_mounts_locked(BootMount*, unsigned capacity, unsigned& count);
long initialize_boot_namespace(const Path& disk = {}, unsigned restrictions = 0);
/// Owning snapshot. The early embedded view can be replaced once at disk-root activation.
MountNamespace* acquire_boot_namespace();

/**
 * Internal VFS lease integration; ancestry exclusion must already be held.
 */
void namespace_read_lock(MountNamespace&, unsigned& token);
void namespace_read_unlock(MountNamespace&, unsigned token);
const MountTopology& namespace_topology_locked(MountNamespace&);
size_t mount_propagation_groups();
void mount_namespace_test();
void mount_propagation_test();
}
