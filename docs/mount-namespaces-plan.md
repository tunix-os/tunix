# Per-process mount namespaces: proposed design

The user chose per-process mount namespaces before wiring the optional /proc and
/sys compatibility provider. This document is a proposal, not implemented ABI.
The runtime loader and optional observation adapters are committed. The servicefs
backend has live kernel-provider coverage; authenticated userspace publication
and compatibility views wait for this namespace design.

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
preserves the process's namespace. Threads normally share their process's context.

Linux mount namespaces provide useful source-compatibility semantics, but these
APIs are not POSIX. Native descriptor capabilities remain authoritative; Linux
clone/unshare/setns wrappers should expose only the qualified subset.

## Proposed stages

1. Refactor Path and mount ownership while preserving a single boot namespace.
   Remove global dentry cover links from resolution. Move covered-root traversal,
   getcwd and mount-relative flags into attachment-aware operations. Preserve
   root/devfs/recovery boot behavior, owning paths and detached-directory lifetime.
2. Add namespace objects and transactional bounded topology cloning. Share
   filesystem backing; use independent attachment trees and per-namespace
   topology locks. Keep filesystem directory mutation locks distinct. Audit
   rename/unlink of mountpoints across namespaces and lock ordering. Start with
   an indexed mountpoint lookup and bounded eager topology copies; optimize
   copying only after evidence. Do not hold topology locks across service RPC.
3. Add process filesystem contexts, inheritance and descriptor-based native
   create/query/enter operations. Prepare the full context before atomic switch;
   failure preserves namespace, root and cwd. Remap root/cwd into copied views
   using attachment identity, not reconstructed path strings. Define inaccessible
   root/cwd behavior for namespace entry explicitly. Initial switching should be
   single-threaded, with unsafe shared FS contexts rejected. Support relevant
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

## Proposed initial boundaries and decisions

- Inheritance: share the namespace on ordinary fork; copy topology explicitly.
  All threads in a native process share its filesystem view. Recommend
  single-threaded namespace switching initially; per-thread FS-context switching
  and CLONE_FS interactions require a separate expansion if requested now.
- Propagation: recommend private mounts only initially. Do not implement Linux
  shared/slave propagation, recursive bind, overlay or automount behavior until
  separately designed. No silent propagation between independently copied views.
- Authority: recommend ordinary unconfined processes may clone their current
  view, but attachment rights must be explicitly delegated for a particular
  namespace and subtree/provider. Initial init/supervisor policy grants only
  compatibility views. A namespace handle needs distinct inspect/clone/join/
  manage rights; transferring a handle must not silently grant all of them.
  Root-only namespace administration is a smaller alternative to decide on.
- Existing open FDs remain valid and pinned to their original mounts; namespace
  switching does not revoke previously granted file access. This is view
  isolation, not a complete sandbox. Confined code must not gain pathname or
  namespace-entry authority from creating a new view. getcwd must explicitly
  report paths unreachable from the selected root rather than inventing a name.
- Keep per-attachment restrictions additive to backing limits. A read-only
  filesystem cannot become writable through a new mount, and restricted
  compatibility mounts cannot enable privileged execution. Define secure-exec
  behavior before permitting untrusted attachment changes.

Decisions pending: initial process/thread switching semantics, mount propagation
scope and delegation versus root-only namespace administration. Do not implement
namespace mutation or compatibility mount publication until this review resolves
the requested scope.

References: Linux mount_namespaces(7), unshare(2) and setns(2) from the Linux
man-pages project. They guide wrapper semantics, not native authority policy:
https://man7.org/linux/man-pages/man7/mount_namespaces.7.html
https://man7.org/linux/man-pages/man2/unshare.2.html
https://man7.org/linux/man-pages/man2/setns.2.html
