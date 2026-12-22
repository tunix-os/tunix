# Process mount namespaces

Process-wide filesystem views, shared/slave propagation and scoped compatibility
publication are implemented. This is a bounded native API with selected Linux
source-compatibility wrappers, not POSIX mount semantics or full Linux namespaces.

## Objects and ownership

A filesystem owns inode/cache/media or service backing. A mount attachment pins
that backing and records its root, covered path, restrictions and incarnation.
A namespace owns an attachment topology; an owning Path pins both attachment and
dentry. Filesystem contexts independently retain namespace, root, cwd and umask.
Credentials and descriptor tables remain separate authorities.

Ordinary fork shares namespace membership and snapshots root/cwd/umask. Threads
share the process context; exec preserves membership. Explicit namespace cloning
copies attachments, not file contents. Writes through separate views still reach
shared backing. Root/cwd remapping uses attachment identity, never path strings.
Detached or foreign clone inputs return EXDEV; unreachable getcwd returns ENOENT.

A [confined worker](confinement.md) can take a private snapshot starting at
a directory FD. Only the selected root and visible descendant attachments
are published. Backing renames can move an attachment into or out of the
selected subtree without changing the namespace revision. The clone checks
membership again under the publication lock. Relative walks recheck saved
directory ancestry while holding the same leases used for lookup.

Namespaces and attachment records allocate on demand under the kernel metadata
byte budget. Detached views remain charged while paths retain them.
`fs.mount-max` defaults to 100,000 published attachments per namespace, matching
Linux. Propagated mounts check all recipient namespaces before publication.
Lowering the limit applies to new mounts. Existing mounts can still be cloned
or detached. Namespace and view
identities never recycle. Final release runs in sleepable context without
external topology locks. Backing pins drop after locks release.

`user.max_mnt_namespaces` limits new namespaces per creator effective UID.
The default scales with managed RAM following Linux's boot thread-budget rule.
Lowering it gates new creation with ENOSPC, including raw CLONE_NEWNS and
descriptor-based cloning. Passing a descriptor or changing credentials keeps
the charge with the original creator until the namespace's final release.
[Linux creator accounting](https://github.com/torvalds/linux/blob/master/fs/namespace.c#L4106-L4137) ·
[Linux boot default](https://github.com/torvalds/linux/blob/master/kernel/fork.c#L765-L784)

Native disk administration uses separate [mount capabilities](mount-filesystems.md);
namespace handles alone retain no mount-management rights.

## Authority and process entry

TU_NAMESPACE exposes OPEN/CLONE/ENTER/QUERY/NARROW through descriptor-backed
inspect/copy/join rights. IDs alone grant nothing. Derivation and SCM_RIGHTS retain
both handle attenuation and outer FD restrictions. Handles are mandatory CLOEXEC;
selected membership survives exec. Creating a view grants no device, storage,
service-image or general mount-management authority.

Entry prepares a replacement context, takes the process image gate and requires
exactly one actual kernel task. Libc joins its hidden helper and restarts it on
demand. Mount and network context changes share the same retirement check.

| Other task | Result |
| --- | --- |
| Linked application thread or raw clone | Return EBUSY immediately. |
| Already unlinked, finishing its final futex wake | Park on the process event queue until the task count reaches one. |
| No other task | Proceed immediately. |

Entry keeps the caller's umask and credentials. Confined processes cannot create/enter views to recover pathname
access, and signed roles cannot change their controlled launch view.

| Request | Effect on the filesystem view |
| --- | --- |
| `unshare(CLONE_NEWNS)` | Give the calling process a copied view. Preserve propagation relationships. |
| Process `clone(CLONE_NEWNS)` | Start the child in a copied view, preserving propagation. |
| `setns` | Join the view named by an authorized handle, subject to the single-task entry rule above. |
| `TU_NS_ISOLATE` when copying | Leave all peer and master groups in the copy. |
| `CLONE_FS` or thread-local entry | Rejected. All threads in a Tunix process share the view. |

Filesystem contexts retain independent references so a future compatibility
interface could support per-thread references.

## Traversal and restrictions

Normal boot imports root, devfs, recovery and selected storage into a permanently
owned boot namespace. Process VFS and executable lookup carry the selected view.
Relative directory-FD operations retain the descriptor's original tree, even after
namespace entry; absolute paths use the selected root. Detached roots never reconnect
to replacements. Cross-attachment links/renames fail EXDEV even on shared backing.
Namespace isolation does not revoke previously granted descriptor authority.

readonly/nosuid/noexec/nodev restrictions are additive to backing limits and survive
clone, propagation, retained descriptors and executable snapshots. Readonly devfs
still allows device-content writes unless nodev rejects the open. Backend directory
cookies/names are retained while VFS resolves visible inode identity in the original
published tree. Ext2 supplies canonical backing identities. Under the original
tree’s topology lease, VFS checks its bounded attachment table for a possible
cover of that parent and inode. An ordinary name needs no second ext2 lookup.
Possible covers use name lookup to distinguish hard links. Dot entries retain
their original-view root and parent rules.

## Locking and atomic publication

Clone pins a parent-before-child snapshot, allocates outside topology locks, then
rechecks the source revision. Conflicting edits return EAGAIN; allocation/quota
failure leaves outputs empty and the source unchanged.

Scoped walks pin the selected namespace and up to two original FD trees. They lock
namespaces by identity and unique backing ancestry leases by address, then release
global admission before backend I/O. The ordered indexes and a shared reader
stripe token let walks acquire and release backing locks without scratch storage.
Backends must not reacquire global admission
while those leases are held. Drop local locks before namespace pins. Legacy boot
construction and raw-table fixtures retain the global fallback.

Mutation uses global publication admission and exclusive backing ancestry.
Shared/slave events prepare and pin every destination before commit, revalidate
revisions under identity-ordered local writers, and either commit all recipients
or leave all unchanged. Allocation, RPC, callbacks and final reclamation stay outside
commit. Propagation groups are allocated on demand, charge the kernel metadata
budget and use a live identity index. Slave groups retain a reference to their
upstream group even after its last mount leaves.

Removing the last reference
can retire a chain of groups, which the writer frees iteratively after dropping
publication exclusion. Shared-slave events flow downstream only. Retired IDs
never retarget new groups. Propagation configuration is a trusted kernel API.
Mount-handle scope checks follow attachment ancestry and directory parents
under their leases. The syscall pathname length limit does not cap the number
of parents. A mount covering a retained handle's boundary does not acquire
authority from that handle.

## Compatibility services and validation

The signed compatibility factory delegates a fixed private view with restrictive
/proc and /sys attachments through an explicit connection capability. It cannot
mutate the source view or select arbitrary providers. Provider retirement detaches
all nonroot attachments of its backing, including private clones. It batches
transferred pins through the detached records themselves, without allocating
scratch. Completed snapshots survive and stale directory handles never retarget.
See [compatibility views](observation-compatibility.md) for formats and commands.

Run test-mount-propagation for graph/event changes and test-userspace for live
context, capability, clone, admission, rollback and traversal cases. Growth tests
propagate across 96 namespaces, clone and list 98 attachments in one namespace,
and retain 2,100 detached views. The live suite clones and retires 2,100
independent propagation groups and exercises rollback when group preparation
runs out of memory.

The host graph test covers 4,096 peers and a 4,096-group
chain. Architecture changes
also require host tests, explicit hardware/AUTO/masked service profiles and ext2-root
regression coverage. Existing 9950X validation covers these profiles, concurrent
publication during paused walks and shared-backing rename exclusion; it does not
establish throughput or physical-hardware behavior.

The worker launch API fixes the root before execution. General-purpose
`chroot`, recursive bind/overlay mounts and per-thread views remain outside
this interface.
