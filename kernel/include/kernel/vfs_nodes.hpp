// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (c) 2026 Tunix contributors

#pragma once
#include <kernel/mounted_partition.hpp>
#include <kernel/vfs_path.hpp>
#include <kernel/object_index.hpp>
#include <stddef.h>
#include <tunix/abi.h>
#include <tunix/fs_info.h>

namespace kernel::thread {
class Mutex;
}

namespace kernel::file_pages {
struct Source;
}

namespace kernel::local_socket {
struct Socket;
}

namespace kernel::vfs {
namespace fsnotify {
struct Mark;
}
struct Directory;
struct Filesystem;
struct Operations;
struct WholeFileLocks;
struct RecordRange;
struct RecordChannel;
class MountTopology;

/**
 * Type, mount and operation identity stay immutable. Dynamic metadata uses
 * metadata_lock; names/ancestry use NamespaceRead and the rename writer lease.
 * Bootstrap objects keep their initial owner forever. Dynamic backends install
 * destroy callbacks and take ownership pins on every non-null dependency before
 * publication: dentry -> parent/inode, inode -> mount, mount -> covered path.
 * root/mounted are topology edges, not extra references. A mount publisher must
 * retain its root until detachment; it cannot drop that pin while visible.
 * A root's self-parent is the sole non-owning ancestry edge. Destroy callbacks
 * reclaim only the object itself; release() retires the saved dependency pins.
 */
struct MountAncestry {
    void (*destroy)(MountAncestry*);
};

/**
 * Filesystem backing and legacy boot publication state.
 * Scoped namespace attachments use MountView; sharing a Mount does not mean two
 * callers share a namespace or attachment policy. Keep backend identity stable.
 * @see [Subsystem contract](vfs-foundations.md)
 */
struct Mount {
    Dentry* root;
    Dentry* covered;
    uint64_t device;
    const Filesystem* filesystem;
    unsigned references = 1;
    void (*destroy)(Mount*) = nullptr;
    bool attached = true; ///< Topology-protected; detached roots cannot escape via covered.
    bool read_only = true;
    block::MountedPartition storage_observation{};
    Mount* legacy_next = nullptr; ///< Borrowed legacy publication registry; ancestry protected.
    bool nosuid = true; ///< Privileged exec needs explicit mount policy, never stored bits alone.
    MountAncestry* ancestry = nullptr; ///< Lazily published before the first scoped view.
    unsigned retained_views = 0; ///< Atomic: published, detached and prepared attachment objects.
    void (*view_retired)() =
        nullptr; ///< Optional nonblocking reclamation hint; no borrowed arguments.
    fsnotify::Mark* notification_head = nullptr; ///< Weak backing list for final unmount.
    uint64_t notification_epoch = 0; ///< Advances on final withdrawal, before republication.
    uint32_t child_interest = 0;     ///< Atomic union of directory interest in ordinary file I/O.
    uint64_t child_counts[6]{};      ///< Counts by ABI bit ACCESS through OPEN, across all UIDs.
    /// Private, non-republishable backing only. Release namespace-owned links
    /// iteratively when the last view (including open path pins) goes away.
    /// Called in thread context with the view's root reference still held.
    void (*drain)(Mount&) = nullptr;
    unsigned published_views = 0, published_roots = 0; ///< Ancestry-protected observation counts.
    unsigned filesystem_options = 0; ///< Effective backend policy, shared by every view.
    void (*publication_changed)(Mount&) =
        nullptr; ///< Nonblocking observation only; no IO/allocation.
};

enum MountRestriction : unsigned {
    mount_readonly = 1,
    mount_nosuid = 2,
    mount_noexec = 4,
    mount_nodev = 8,
    mount_restriction_mask = 15
};

/** Translate the internal attachment policy to the shared native/statvfs flag
 * layout. Keep this conversion explicit: internal noexec/nodev bit order differs. */
constexpr unsigned mount_information_flags(unsigned policy) {
    return ((policy & mount_readonly) ? unsigned(TU_FS_READONLY) : 0u) |
           ((policy & mount_nosuid) ? unsigned(TU_FS_NOSUID) : 0u) |
           ((policy & mount_nodev) ? unsigned(TU_FS_NODEV) : 0u) |
           ((policy & mount_noexec) ? unsigned(TU_FS_NOEXEC) : 0u);
}

/// Decode native/statvfs flags into the internal attachment policy.
constexpr unsigned mount_policy_flags(unsigned flags) {
    return ((flags & TU_FS_READONLY) ? unsigned(mount_readonly) : 0u) |
           ((flags & TU_FS_NOSUID) ? unsigned(mount_nosuid) : 0u) |
           ((flags & TU_FS_NODEV) ? unsigned(mount_nodev) : 0u) |
           ((flags & TU_FS_NOEXEC) ? unsigned(mount_noexec) : 0u);
}

unsigned mount_restrictions(const Path&);
/// Nonrecycled dynamic backing identity; zero means exhaustion. Boot fixtures
/// use the reserved low 32-bit range. Attachments/clones reuse backing identity.
uint64_t new_filesystem_identity();

/**
 * One attachment can outlive its namespace publication through an open Path.
 * Root owns the backing filesystem indirectly via its inode. covered retains
 * the exact parent attachment, not just its dentry. These ownership edges are
 * immutable after construction; a publisher separately owns visibility/state.
 * Legacy boot construction uses Mount's topology fields; process traversal uses views.
 *
 * Factories retain root and charge backing.retained_views exactly once before
 * publication; final release balances both even for unpublished preparations.
 *
 * One exact namespace attachment, independently retained by paths and files.
 * Detach ends visibility, not object lifetime. A retired view is never republished
 * or silently retargeted to a replacement service/backing.
 * @see [Subsystem contract](mount-namespaces.md)
 */
struct MountView {
    Mount* backing = nullptr;  ///< Borrowed through root; never inferred from covered.
    Dentry* root = nullptr;    ///< One owned reference, acquired before publication.
    Path covered;              ///< Owning parent location, including its original mount view.
    uint64_t identity = 0;     ///< Nonrecycled attachment identity, not join authority.
    unsigned restrictions = 0; ///< Immutable additive policy; backing limits still apply.
    unsigned references = 1;
    void (*destroy)(MountView*) = nullptr;
    const MountTopology* publication =
        nullptr; ///< Borrowed while indexed; cleared before retirement.
    ObjectNode identity_index, cover_index, inode_index, backing_index; ///< Topology-owned.
    MountView *published_previous = nullptr, *published_next = nullptr; ///< Topology order.
    unsigned published_children = 0;         ///< Checked under the topology lease.
    fsnotify::Mark* retired_marks = nullptr; ///< Last view takes the backing list in O(1).
    MountView* retirement_next = nullptr;    ///< Private batch link after publication is withdrawn.
    uint64_t propagation = 0; ///< Active group token, ancestry writer protected; cleared on detach.
    bool directory_root = false; ///< Immutable directory boundary in a private rooted namespace.
    bool published_once = false; ///< Ancestry writer protected; never republish a retired view.
};

/** Backing inode identity; owning paths add attachment/namespace policy separately.
 *
 * Backend inode object shared by paths that refer to the same backing object.
 * Use metadata_lock for mutable metadata and the topology leases for ancestry;
 * mode bits alone do not encode all per-attachment or descriptor restrictions.
 * @see [Subsystem contract](vfs.md)
 */
struct Node {
    Mount* mount;
    uint64_t inode; ///< Backend inode number, interpreted together with the mount.
    uint32_t mode;  ///< Object type and permission bits; attachment policy is separate.
    uint64_t device;
    const uint8_t* data;
    size_t bytes;
    const Operations* operations; ///< Immutable dispatch table for this inode kind.
    uint32_t uid = 0, gid = 0;
    unsigned references = 1;
    void (*destroy)(Node*) = nullptr;
    thread::Mutex* metadata_lock = nullptr;
    file_pages::Source* file_source =
        nullptr; ///< Canonical regular-file residency, owned by inode.
    Directory* children = nullptr;
    uint64_t links =
        0; ///< Dynamic count, or explicit immutable alias count; zero uses bootstrap defaults.
    void* fifo_state = nullptr;      ///< Active named pipe; protected by the inode metadata mutex.
    fsnotify::Mark* marks = nullptr; ///< Protected by the inode notification stripe.
    uint32_t notify_mask = 0;        ///< Atomic interest summary. Zero permits inode cache pruning.
    bool transient_identity = false; ///< Synthesized per lookup, so no stable inode to watch.
    RecordChannel* record_channel =
        nullptr;                        ///< Live contention channel, under the record-lock gate.
    RecordRange* record_head = nullptr; ///< Advisory ranges, protected by the record-lock gate.
    WholeFileLocks* whole_file_locks = nullptr; ///< Inode-local flock ownership and wait state.
    local_socket::Socket* local_socket =
        nullptr; ///< Weak live binding, guarded by the socket inode shard.
};

/** Name-to-inode link; retained references may outlive unlink or mount detachment.
 *
 * Directory entry with separately managed name, inode and ancestry lifetime.
 * A retained unlinked entry can still back an open file. Do not derive current
 * namespace visibility from this object without the owning attachment.
 * @see [Subsystem contract](vfs-foundations.md)
 */
struct Dentry {
    const char* name;
    Dentry* parent;
    Node* node;
    Mount* mounted = nullptr;
    unsigned references = 1;
    void (*destroy)(Dentry*) = nullptr;
    Dentry* hash_next = nullptr;
    uint64_t name_epoch = 0;  ///< Negative lookup generation under the backend cache lock.
    uint64_t cookie = 0;      ///< Directory enumeration position; not a pointer or FD.
    bool linked = true;       ///< Current name visibility; false does not invalidate retained pins.
    unsigned mount_views = 0; ///< Published covers across namespaces; ancestry writer protected.
    char* mutable_name = nullptr; ///< Private inline storage in managed dentries.
};

}
