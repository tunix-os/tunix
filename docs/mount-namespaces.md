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

The factory bounds live namespaces to 32 and retained views to 2048. Each topology
indexes up to 64 attachments. Detached views remain charged while paths retain
them. Namespace/view identities never recycle. Final release runs in sleepable
context without external topology locks; backing pins drop after locks release.

Native disk administration uses separate [mount capabilities](mount-filesystems.md);
namespace handles alone retain no mount-management rights.

## Authority and process entry

TU_NAMESPACE exposes OPEN/CLONE/ENTER/QUERY/NARROW through descriptor-backed
inspect/copy/join rights. IDs alone grant nothing. Derivation and SCM_RIGHTS retain
both handle attenuation and outer FD restrictions. Handles are mandatory CLOEXEC;
selected membership survives exec. Creating a view grants no device, storage,
service-image or general mount-management authority.

Entry prepares a replacement context, takes the process image gate and requires
exactly one actual kernel task, including retiring tasks and hidden libc helpers.
Libc retires its reaper and restarts it lazily; it never stops application siblings.
Live siblings or unknown raw clones yield EBUSY. Entry keeps the caller's umask and
credentials. Confined processes cannot create/enter views to recover pathname
access, and signed roles cannot change their controlled launch view.

unshare(CLONE_NEWNS), setns and process clone(CLONE_NEWNS) expose this subset.
CLONE_NEWNS preserves propagation; TU_NS_ISOLATE leaves all peer/master groups.
CLONE_FS and thread-local entry are rejected. Independently retained contexts leave
room for future per-thread compatibility without silently changing native behavior.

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
global admission before backend I/O. Backends must not reacquire global admission
while those leases are held. Drop local locks before namespace pins. Legacy boot
construction and raw-table fixtures retain the global fallback.

Mutation uses global publication admission and exclusive backing ancestry.
Shared/slave events prepare and pin every destination before commit, revalidate
revisions under identity-ordered local writers, and either commit all recipients
or leave all unchanged. Allocation, RPC, callbacks and final reclamation stay outside
commit. Shared-slave events flow downstream only; retained orphan master IDs never
retarget new groups. Propagation configuration is a trusted kernel API.

## Compatibility services and validation

The signed compatibility factory delegates a fixed private view with restrictive
/proc and /sys attachments through an explicit connection capability. It cannot
mutate the source view or select arbitrary providers. Provider retirement detaches
all nonroot attachments of its backing, including private clones, using prepaid
scratch. Completed snapshots survive; stale directory handles never retarget.
See [compatibility views](observation-compatibility.md) for formats and commands.

Run test-mount-propagation for graph/event changes and test-userspace for live
context, capability, clone, quota, rollback and traversal cases. Architecture changes
also require host tests, explicit hardware/AUTO/masked service profiles and ext2-root
regression coverage. Existing 9950X validation covers these profiles, concurrent
publication during paused walks and shared-backing rename exclusion; it does not
establish throughput or physical-hardware behavior.

Generic mounts/backends, recursive bind/overlay, chroot, per-thread views and private
proc metadata remain extensions, not unfinished stages of the implemented API.
