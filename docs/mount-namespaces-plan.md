# Per-process mount namespaces: implementation plan

The six implementation stages are complete. Process-wide filesystem contexts,
attachment-aware paths, shared/slave propagation, scoped namespace handles,
local traversal leases and signed compatibility publication are implemented.
See [observation compatibility](observation-compatibility.md) for commands,
provider authority, quotas and supported formats. The stage descriptions retain
the approved design; the checkpoint notes below record incremental validation.

## Object model

Separate filesystem backing from mount attachment and process filesystem context.
A filesystem instance owns inode/cache/media/service backing. A mount attachment
pins that instance and records its root, covered path, namespace membership,
restrictions and incarnation. A namespace owns a bounded mount topology. A path
pins both a mount attachment and a dentry, rather than inferring its topology
from the inode's filesystem. A filesystem context holds namespace, root, cwd and
umask. Credentials and descriptor tables remain separate authorities.

Copying a namespace copies mount topology, not files or filesystem state. File
writes still reach the same underlying filesystem; a private /proc mount is
visible only in the copied namespace. Inode/dentry identity and disk cache/backing
remain shared. Normal fork should share the namespace and copy the calling
process's root/cwd/umask context, preserving current independent-cwd semantics.
Explicit unshare or clone-with-new-namespace creates a private topology. Exec
preserves the process's namespace. Threads share their process's context.

Linux mount namespaces provide useful source-compatibility semantics, but these
APIs are not POSIX. Native descriptor capabilities remain authoritative; Linux
clone/unshare/setns wrappers should expose only the qualified subset.

## Compatibility boundary

The approved compromise keeps the filesystem context independently reference
counted. Native membership remains process-wide, with single-thread-only switches.
A future Linux compatibility implementation could attach context references to
individual threads without redesigning mount topology or propagation. That is an
extension point, not current per-thread namespace support. Unsupported thread-local
operations must fail explicitly; a wrapper must never silently switch every thread.
Ports that require worker-local namespace entry need a helper process or that
future extension. Libc cannot safely tear down and recreate arbitrary app threads.

## Implementation stages

1. Refactor Path and mount ownership while preserving a single boot namespace.
   Remove global dentry cover links from resolution. Move covered-root traversal,
   getcwd and mount-relative flags into attachment-aware operations. Preserve
   root/devfs/recovery boot behavior, owning paths and detached-directory lifetime.
2. Add namespace objects and transactional bounded topology cloning. Share
   filesystem backing; use independent attachment trees and per-namespace
   topology locks. Add peer groups, acyclic master/slave relationships and atomic
   multi-namespace propagation transactions before exposing shared mounts.
   Keep filesystem directory mutation locks distinct. Audit
   rename/unlink of mountpoints across namespaces and lock ordering. Start with
   an indexed mountpoint lookup and bounded eager topology copies; optimize
   copying only after evidence. Do not hold topology locks across service RPC.
3. Add process filesystem contexts, inheritance and descriptor-based native
   create/query/enter operations. Prepare the full context before atomic switch;
   failure preserves namespace, root and cwd. Remap root/cwd into copied views
   using attachment identity, not reconstructed path strings. Define inaccessible
   root/cwd behavior for namespace entry explicitly. Switching requires
   exactly one live process thread, serialized against creation/retirement. Support relevant
   clone/unshare/setns wrappers without claiming complete Linux behavior.
4. Add scoped namespace/mount capabilities and strict read-only/noexec/nosuid/nodev
   attachment policies for compatibility services. Creating a namespace does not
   confer authority to mount disks or devices, weaken inherited restrictions,
   replace an authenticated service image, or acquire another namespace. Enforce
   quotas including detached attachments, retained namespace handles and open
   paths. Namespace IDs are observations, not join authority. Audit secure exec,
   image snapshots, symlink traversal and descriptor transfer against these rules.
5. Connect the signed compatibility provider to an explicitly selected namespace
   through bounded publication authority. The provider formats public native
   observations; the kernel retains mount, permission and lifetime control. Its
   supervisor manages readiness, death and explicit restart. Retire old service
   mounts and publish fresh instances without retargeting old directory/file
   handles. Keep private process metadata gated on separate scoped authorization.
6. Validate and integrate. Two processes should see different /proc/sys mounts
   while sharing ordinary ext2 data. Cover fork/exec, openat/fchdir/getcwd,
   directory-FD transfer, namespace handles, detached mounts, interrupted/failed
   cloning, concurrent lookup/mutation, quota rollback, provider death/restart,
   privileged exec and OOM. Run host policy/lifetime tests plus sequential BIOS/
   UEFI production, root-filesystem, service-execution and bridge tests. Finally
   exercise actual ported utilities against the selected compatibility views.

## Approved decisions

- Inheritance: share the namespace on ordinary fork; copy topology explicitly.
  All threads in a Process share one filesystem view. A process must reduce to
  one kernel-visible thread before switching, then may spawn threads again. This
  is the native contract, not merely an initial per-thread implementation limit.
  Serialize switch admission with thread creation and actual retirement. Libc's
  hidden reaper must quiesce too; do not exempt userspace helpers from the kernel
  count. Independent per-thread filesystem views are outside the approved scope.
- Propagation: implement private, shared and slave mounts, including shared peer
  groups that receive one-way propagation from a master group. Namespace copying
  preserves explicitly shared relationships; requesting an isolated view makes
  them private or slave as appropriate. Peer/group membership is explicit authority,
  not a side effect of possessing an observation ID. Receiving propagated events
  does not grant permission to originate events into the upstream group. Recursive bind, overlay and
  automount are separate extensions, not prerequisites for shared/slave events.
- Authority: ordinary unconfined processes may clone their current
  view, but attachment rights must be explicitly delegated for a particular
  namespace and subtree/provider. Initial init/supervisor policy grants only
  compatibility views. A namespace handle needs distinct inspect/clone/join/
  manage rights; transferring a handle must not silently grant all of them.
- Existing open FDs remain valid and pinned to their original mounts; namespace
  switching does not revoke previously granted file access. This is view
  isolation, not a complete sandbox. Confined code must not gain pathname or
  namespace-entry authority from creating a new view. getcwd must explicitly
  report paths unreachable from the selected root rather than inventing a name.
- Keep per-attachment restrictions additive to backing limits. A read-only
  filesystem cannot become writable through a new mount, and restricted
  compatibility mounts cannot enable privileged execution. Define secure-exec
  behavior before permitting untrusted attachment changes.

## Propagation transaction requirements

Shared mount/unmount events reach peer attachments and their downstream slave
attachments; slave-originated events never flow upstream. A shared slave group
can forward events to its own peers and slaves. Reject master-chain cycles and
never use reused identities to reconnect retired peer groups.

Plan the full event closure, validate destination coverage and delegated authority,
reserve every attachment/backing charge, then commit under an ordered set of
namespace topology locks. Allocation, service calls and callbacks remain outside
those locks. Revalidate topology revisions before commit; a conflict or allocation
failure leaves every destination unchanged. Retain existing readonly/nosuid/noexec/
nodev restrictions at every propagated destination. Detach removes topology edges
while open paths keep their original attachment/backing alive.

Separate directory mutation from mount topology: a shared inode's rename can
interact with mountpoints in several namespaces. Cross-namespace mountpoint
bookkeeping must be coherent without a global lock on ordinary pathname walks.
Include unauthorized upstream changes, quota failure midway through fanout,
concurrent namespace exit, stale handles and master retirement in validation.

## Historical implementation checkpoints

The following notes describe each checkpoint at the time it was completed, not
current missing functionality. The final integration is recorded below.

Decisions approved: process-wide view with single-thread-only switches;
shared/slave propagation; scoped capability delegation. Implementation starts
with explicit mount-view path ownership while the boot namespace remains the
only live topology. New scoped paths must not be passed through legacy resolvers
that would discard their attachment identity.

References: Linux mount_namespaces(7), unshare(2) and setns(2) from the Linux
man-pages project. They guide wrapper semantics, not native authority policy:
https://man7.org/linux/man-pages/man7/mount_namespaces.7.html
https://man7.org/linux/man-pages/man2/unshare.2.html
https://man7.org/linux/man-pages/man2/setns.2.html

The first ownership slice adds MountView and attachment-aware Path copy/move/
adoption with same-location comparison. A view retains its root/backing and the
exact covered parent path. Reclamation drains detached view ancestry iteratively.
Host sanitizer tests cover concurrent pins, two views of the same dentry, parent
retention and 20,000-view teardown. Legacy resolution/publication explicitly reject
scoped paths with ENOTSUP until namespace-aware topology replaces their global
edges; kernel namespace tests exercise these guards. Normal boot paths remain
legacy paths, and namespace syscalls/propagation are not yet exposed.

Ownership-slice validation on the 9950X: full host tests, the expanded ASan/UBSan
path/view tests, normal userspace self-tests, required MWAITX/AUTO/masked-fallback
service execution, and AMD-Vi UEFI ext2-root execution passed. Evidence is under
build/namespace-path-{foundation,host,reviewed-live,service,service-auto,
service-masked,root-uefi}.log. This qualifies the legacy boot topology with the
new ownership machinery; it is not yet namespace isolation/propagation coverage.

The filesystem-context slice moves root/cwd/umask into a separately reference-counted
object owned by Process. Fork snapshots all three under one short lock; native
threads share the object and exec retains it. Controlled service launch still
starts with the boot root and its configured mask. Metadata charging includes the
context allocation, and failed construction drops it through normal process cleanup.
The later boot-integration slice uses this root/namespace ownership for lookup.
No namespace switching or per-thread compatibility is exposed by this slice.

Context-slice validation on the 9950X passed: full host tests, BIOS userspace
(including explicit thread sharing, fork independence and exec preservation),
required MWAITX/AUTO/masked-fallback service execution, and AMD-Vi UEFI ext2-root
execution with persistent mutation and clean e2fsck. The required MWAITX run
recorded hardware attempts with zero PAUSE fallback. Evidence is under
build/namespace-context-{host,live,service,auto,masked,root-uefi}.log. These tests
qualify context ownership in the existing boot topology, not namespace isolation.

The attachment-traversal slice adds MountTopology, a bounded 64-attachment index
with exact (parent view, covered dentry) keys and constant-time view membership.
It owns publication pins; removal transfers the pin for release after topology
exclusion. Entries are preallocated, edits do not allocate or call backends, and
failed admission preserves the revision and all ownership. A view has one
publication lifetime. Mounted descendants prevent parent removal; retained paths
cannot reconnect to a replacement attachment or escape a detached root via `..`.

Scoped resolver/getcwd entry points consume this index and preserve attachment
identity through child lookup, mount crossing, `..` and missing-final-component
results. Absolute paths and absolute symlink targets use the supplied table root.
The legacy resolver remains in service for ordinary boot/process paths and still
rejects explicit views. Legacy getcwd now accepts an owning Path and rejects
explicit views too, rather than silently discarding their attachment identity. The later boot-integration slice wires scoped open/enumeration to process contexts. The scoped table is currently a trusted kernel interface, not
mount authority or a userspace ABI; attachment restrictions and propagation are
still pending. The index uses the existing global ancestry read/write lease for
now; per-namespace locking must accompany namespace cloning/publication.

A shared dentry now counts scoped covers across all views. Managed directories,
VFS mutation admission and disk-backend retirement honor that count alongside
legacy mountpoints. This prevents unlink/rename or backing retirement from
ignoring a cover visible only in another view. It does not authorize new mounts
or update public block-device mount observations before normal publication is
migrated.

Attachment-slice validation on the 9950X passed: ASan/UBSan index/lifetime/capacity
checks and the full host suite; BIOS userspace self-tests with actual scoped VFS
lookups, nested `..`, independent covers, getcwd, missing components, cross-view
mountpoint mutation refusal and retained detached paths; required MWAITX/AUTO/
masked-fallback service execution; and AMD-Vi UEFI ext2-root mutation/persistence
with clean e2fsck. Required MWAITX recorded hardware attempts and zero PAUSE
fallback. Evidence: build/namespace-topology-{host,full-host,reviewed-live,
service,auto,masked,root-uefi}.log. This qualifies trusted attachment traversal,
not process-visible namespace switching or propagation.

The namespace-owner slice adds a trusted MountNamespace object with independent
reference counting, a local topology reader/writer lock, monotonic nonrecycled
namespace/view identities, and limits of 32 live namespaces and 2048 retained
factory-created views. Detached views remain charged until their last owning
Path disappears. Namespace final release drains publications under exclusion,
then releases backing references outside locks. It can retire the whole table
even at revision exhaustion; a drained table cannot be reopened.

Cloning pins a parent-before-child snapshot, including after index-slot reuse,
then allocates replacement views outside topology locks. Covered paths, root and
cwd are remapped by exact attachment identity onto the same backing dentries.
Commit rechecks the source revision and returns EAGAIN on a conflicting edit.
Partial admission rolls back before unlocking; final pin reclamation stays outside
locks. Allocation/quota failure leaves the source unchanged and all outputs empty.
Root/cwd in a detached or foreign attachment return EXDEV; an unlinked dentry in
an otherwise live attachment remains an owning path and need not have a getcwd
name. Trusted callers must hold a namespace reference throughout each operation.
Final namespace release is sleepable and requires no externally held topology lock.

Lock order is the shared ancestry lease, then the namespace-local topology lock.
The ancestry writer still serializes attachment publication and cross-view dentry
cover accounting during migration. Local namespace locks are in place, but this
slice does not claim independent concurrent publication across namespaces yet.
Backend lookup retains the existing sleeping read-lease contract; no service RPC
or allocation is performed by the clone commit itself.

These APIs are kernel-only preparation for the approved shared/slave design.
There is no shared/slave configuration to copy yet: peer/master memberships and
multi-namespace propagation transactions must be integrated before clone/join
are exposed to userspace. This is not a decision to ship private-only namespaces.
The subsequent boot-integration slice migrates normal traversal; process
switching, authority and propagation remain pending.

Namespace-owner validation on the 9950X passed: full host tests with sanitizer
snapshot ordering/drain lifetime checks; BIOS kernel/userspace tests for real
clone traversal and shared backing, root/cwd identity remap, namespace destruction
with retained paths, 32-namespace/2048-view quotas, partial clone OOM rollback and
a second thread editing the source during paused preparation (EAGAIN with empty
outputs and exact accounting); required MWAITX/AUTO/masked-fallback service
execution; and AMD-Vi UEFI ext2-root persistence with clean e2fsck. The required
MWAITX run used hardware waits with zero PAUSE fallback. Evidence:
build/namespace-clone-{host,full-host,reviewed-live,service,auto,masked,root-uefi}.log.
The preparation barrier is compiled only into self-test kernels; normal kernels
have no test callback or pause. These results cover trusted cloning mechanics,
not process namespace selection or shared/slave propagation.

Normal boot now snapshots the legacy construction tree after root/storage
selection and imports root, devfs, recovery and active storage attachments into
a permanently owned boot namespace. Every Process context pins its namespace;
ordinary fork shares it, threads share the context and exec preserves it.
Controlled services continue to start with a fresh boot-view context under the
existing launch policy. VFS lookup/open/mutation/getcwd/enumeration, ACL changes,
executable lookup and interpreter loading carry the selected namespace explicitly.
Service open waits still occur after topology leases are released.

Backend directory records retain their cookies/names; the VFS corrects visible
inode/type identity through the descriptor's original published attachment tree,
including `..` and foreign directory descriptors. A concurrent unlink may leave the already-copied
record, as before. Cross-attachment hard links/renames return EXDEV even when the
backing filesystem is shared. New files inherit their parent's owning view.

Attachments have immutable readonly/nosuid/noexec/nodev restrictions. Effective
policy includes backing readonly/nosuid limits; child attachments inherit explicit
parent restrictions without making every submount of an immutable boot root
readonly. Cloning preserves restrictions. File creation, metadata/ACL mutation,
truncate/write, executable and dynamic-loader image snapshots enforce policy;
image metadata retains nosuid even with a backend image lease. Nodev rejects
new character-device opens; readonly alone does not prohibit device-content writes.
Retained descriptors preserve their original admitted attachment policy.

Boot-integration validation on the 9950X passed: full host tests; BIOS userspace
with scoped paths and direct noexec/nodev/clone-policy tests; required MWAITX,
AUTO and masked service execution; AMD-Vi UEFI ext2-root mutation/persistence
with clean e2fsck; and UEFI ext2-root ACPI reboot/shutdown with filesystem
retirement. Evidence: build/namespace-integration-{host,reviewed-live,service,
auto,masked,root-uefi,power}.log. No namespace switch or propagation syscall is
exposed by this integration stage.


The propagation slice implements private, shared, slave and shared-slave groups
with nonrecycled identities, retained orphan masters and downstream-only event
closure. Clones retain shared membership; ordinary slave copies get independent
singleton groups. Attach/detach prepares every recipient outside locks, pins
namespace lifetime, then revalidates the global event epoch and each local
revision before committing under namespace locks ordered by identity. Allocation,
backend callbacks and final reclamation remain outside commit. Busy descendants,
quota exhaustion and concurrent edits leave every recipient unchanged. Propagated
attachments preserve source and destination restrictions. These trusted controls
do not grant userspace mount authority.

Relative directory-descriptor lookup follows its original published mount tree,
even when the caller selects another namespace; absolute paths use the selected
root. Detached views stop at their own root and never reconnect to replacements.
getcwd continues to return ENOENT for locations unreachable in the selected view.
This distinction follows Linux's original-path mount lookup in
[fs/namespace.c](https://github.com/torvalds/linux/blob/master/fs/namespace.c).
The global ancestry lease still protects these borrowed publication pointers;
removing it from ordinary walks remains an explicit concurrency migration task.

Propagation validation on the 9950X covers graph direction/lifetime under host
sanitizers and the full host suite; real kernel fanout, shared-slave forwarding,
independent slaves, orphan masters, all-or-nothing busy/quota refusal, retained
paths and concurrent preparation/edit/namespace exit. BIOS userspace, required MWAITX/AUTO/masked service execution and AMD-Vi UEFI
ext2-root mutation/persistence with clean e2fsck passed. Required MWAITX recorded
hardware attempts and no PAUSE fallback.
Evidence: build/mount-events-{host,fd-live,service,auto,masked,root-uefi}.log.
Process namespace syscalls, capability delegation and the signed compatibility
provider remain subsequent stages; propagation is not yet a public syscall.


The process-API slice adds TU_NAMESPACE and descriptor-backed OPEN/CLONE/ENTER/
QUERY/NARROW operations. Native handles carry immutable inspect/copy/join rights;
NARROW and CLONE preserve outer FD restrictions as well. SCM_RIGHTS transfer does
not amplify authority. Namespace IDs remain informational. Handles are mandatory
CLOEXEC, while selected membership survives exec. Creating a view grants no
mount-management, storage, device or service-image authority. Capability mode
rejects create/enter operations; delegated inspect/narrow remain available.

A handle captures owning root/cwd paths. CLONE remaps them by attachment identity;
ENTER requires both attachments still published in that namespace and its full
namespace root (EXDEV otherwise). Unlinked cwd dentries remain owning locations;
getcwd can report ENOENT. Entry preserves the caller's umask and credentials,
not the donor's. Context/handle storage has independent metadata charges through
final reclamation. No topology lock spans descriptor publication or copyout.

Entry allocates a replacement context before taking the image gate, which also
serializes clone/exec. Exactly one actual task is required, including off-stack
retirement and hidden libc helpers. Live application siblings produce EBUSY.
Libc drains its reaper's cleanup, retires that helper, and restarts it lazily on
future pthread_create. It never stops/recreates application threads. A bounded
retry accommodates the short clear_tid/task-count retirement tail; unknown raw
clones still cause EBUSY rather than an indefinite wait.

unshare(CLONE_NEWNS), setns(fd, 0/CLONE_NEWNS) and process clone(CLONE_NEWNS) expose
this qualified subset. CLONE_NEWNS preserves propagation relationships; explicit
TU_NS_ISOLATE makes all cloned attachments private. CLONE_FS and per-thread
namespace changes fail explicitly. No chroot, mount(2), recursive bind or full
Linux namespace API is claimed. Signed service roles cannot change their own
controlled launch filesystem context.

Process-API validation on the 9950X passed: full host tests; BIOS userspace with
actual capability transfer/attenuation, failed copyout, quota reclamation,
foreign cwd, fork/exec and CLONE_NEWNS, kernel sibling refusal and libc reaper
retirement/restart; required MWAITX/AUTO/masked service execution; and AMD-Vi
UEFI ext2-root mutation/persistence with clean e2fsck. Required MWAITX recorded
hardware attempts without PAUSE fallback. Evidence:
build/namespace-api-{host,reviewed-live,service,auto,masked,root-uefi}.log.
The remaining work is scoped compatibility publication, the signed provider and
its port validation, plus removing global ancestry exclusion from ordinary walks.


The walk-lock migration replaces the long global ancestry read lease on process
paths with short admission and ordered local leases. A walk pins its selected
namespace and up to two original directory-FD namespaces, locks those trees by
identity, and locks their unique filesystem backings by address. Admission is
released before backend lookup/readlink/image I/O. Detached paths retain their
own backing ancestry lock. Namespace/backing sets are bounded and captured eagerly
(up to 64 attachments per tree); no per-walk heap allocation is required.

Backing ancestry locks are lazily installed before first scoped publication and
reclaimed with their filesystem mount. Namespace mutation retains global writer
admission for cover accounting and ordered exclusive backing ancestry leases;
local readers never reacquire admission. Topology publication takes affected
local writers without filesystem callbacks. Legacy raw-table/kernel fixtures
retain global leases. Backend callbacks must not recurse into namespace admission.
Final namespace pins are released only after all leases are dropped.

The concurrency fixture holds a live scoped read lease while another private
namespace mounts/unmounts the same shared backing. A concurrent rename of that
backing remains blocked until the reader finishes; the original name stays stable
inside the walk. This qualifies lock ordering/progress, not throughput performance.

Walk-lock validation on the 9950X passed: full host tests, BIOS userspace and the
explicit local-lease/peer-publication/rename fixture, required MWAITX/AUTO/masked
service execution, and AMD-Vi UEFI ext2-root mutation/persistence with clean
e2fsck. Required MWAITX recorded hardware attempts without PAUSE fallback.
Evidence: build/namespace-lock-{host,reviewed-live,service,auto,masked,root-uefi}.log.


Compatibility publication integration will reuse a controlled, signed provider's
private connection directory as explicit delegated authority. Only init starts
or explicitly restarts that role. A holder may request an isolated copy of its
current view with fixed readonly/nosuid/noexec/nodev /proc and /sys publications;
it cannot mount into the original boot view, select arbitrary providers, weaken
policies or originate events upstream. Namespace join/inspect handles remain
separate, and confinement still rejects creating/entering views.

The provider receives bounded public-observation request keys through the kernel
bridge, with incarnation-checked fetch/reply and no caller impersonation. Initial
formats will cover CPU inventory/times, uptime, kernel identity and /sys CPU sets;
private process metadata and Linux memory fields lacking native measurements are
excluded. The actual source-port check will use BusyBox's read-only sysctl path
against /proc/sys/kernel; write attempts must fail. compat-run will select the
view only for its child command. Optional init startup/delegation must leave
normal boots without /proc or /sys mounts. Old completed snapshots survive provider
death; all cloned service attachments retire before fresh publication, so old
directory FDs never retarget the replacement.

## Completed integration

The fixed compatibility factory delegates publication through a controlled
connection-directory capability. It returns a private namespace handle rather
than mutating the source. The signed provider, supervisor restart, `compat-run`
and upstream BusyBox sysctl are integrated. Per-instance charges follow retained
backing through provider death. Production tests exercise separate compatibility
views with shared ext2 data, launcher exec, quota rollback/reuse and abrupt provider
retirement across private namespace copies. All six stages are implemented.

Generic user-selected mount/backends, bind/overlay, thread-local namespace entry,
private proc metadata and full Linux proc/sys emulation remain explicit extensions,
not unfinished portions of the selected initial API. Shared/slave mutation is a
trusted kernel interface; public authority exposes the fixed compatibility factory
and attenuable inspect/copy/join handles, not unrestricted topology management.
