#pragma once
#include <kernel/vfs_path.hpp>
#include <stddef.h>
#include <tunix/abi.h>

namespace kernel::thread {
class Mutex;
}

namespace kernel::file_pages { struct Source; }
namespace kernel::vfs {
struct Directory;
struct Filesystem;
struct Operations;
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
    uint64_t storage_observation = 0; ///< Copied partition identity; never disk authority.
    Mount* legacy_next = nullptr;     ///< Borrowed legacy publication registry; ancestry protected.
    bool nosuid = true; ///< Privileged exec needs explicit mount policy, never stored bits alone.
    MountAncestry* ancestry = nullptr; ///< Lazily published before the first scoped view.

};

enum MountRestriction : unsigned {
    mount_readonly = 1,
    mount_nosuid = 2,
    mount_noexec = 4,
    mount_nodev = 8,
    mount_restriction_mask = 15
};

unsigned mount_restrictions(const Path&);

/**
 * One attachment can outlive its namespace publication through an open Path.
 * Root owns the backing filesystem indirectly via its inode. covered retains
 * the exact parent attachment, not just its dentry. These ownership edges are
 * immutable after construction; a publisher separately owns visibility/state.
 * Legacy boot construction uses Mount's topology fields; process traversal uses views.
 *
 * One exact namespace attachment, independently retained by paths and files.
 * Detach ends visibility, not object lifetime. A retired view is never republished
 * or silently retargeted to a replacement service/backing.
 * @see [Subsystem contract](mount-namespaces.md)
 */
struct MountView {
    Mount* backing = nullptr; ///< Borrowed through root; never inferred from covered.
    Dentry* root = nullptr;   ///< One owned reference, acquired before publication.
    Path covered; ///< Owning parent location, including its original mount view.
    uint64_t identity = 0; ///< Nonrecycled attachment identity, not join authority.
    unsigned restrictions = 0; ///< Immutable additive policy; backing limits still apply.
    unsigned references = 1;
    void (*destroy)(MountView*) = nullptr;
    const MountTopology* publication = nullptr; ///< Borrowed while indexed; cleared before retirement.
    uint64_t propagation = 0; ///< Active group token, ancestry writer protected; cleared on detach.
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
    uint32_t mode; ///< Object type and permission bits; attachment policy is separate.
    uint64_t device;
    const uint8_t* data;
    size_t bytes;
    const Operations* operations; ///< Immutable dispatch table for this inode kind.
    uint32_t uid = 0, gid = 0;
    unsigned references = 1;
    void (*destroy)(Node*) = nullptr;
    thread::Mutex* metadata_lock = nullptr;
    file_pages::Source* file_source = nullptr; ///< Canonical regular-file residency, owned by inode.
    Directory* children = nullptr;
    uint64_t links = 0; ///< Dynamic count, or explicit immutable alias count; zero uses bootstrap defaults.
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
    Dentry* directory_next = nullptr;
    Dentry* hash_next = nullptr;
    uint64_t cookie = 0; ///< Directory enumeration position; not a pointer or FD.
    bool linked = true; ///< Current name visibility; false does not invalidate retained pins.
    unsigned mount_views = 0; ///< Published covers across namespaces; ancestry writer protected.
    char* mutable_name = nullptr; ///< Private inline storage in managed dentries.
};

}
