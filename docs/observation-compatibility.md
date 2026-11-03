# Optional observation source adapters

`make compat-observe` builds `libtunix-observe.so` and `.a`. The DSO is available
in embedded /lib and newly created ext2 roots, but is loaded only on request.
Existing persistent roots are preserved; the copy in `/recovery/lib` is available
after booting an updated kernel. Installing an updated /lib into an existing
root remains an explicit maintenance action.

Ports opt into `userspace/compat/include` ahead of the native headers and either
link the archive or use the native runtime loader. These headers are not added to
the ordinary libc include path. The library uses the application's native libc
and typed hardware-query ABI; it adds no service identity or hardware authority.
This is source compatibility, not Linux/BSD binary compatibility.

Implemented functions:

- GNU `get_nprocs()` returns the native online CPU count. Unlike glibc's customary
  fallback, a denied/unavailable query returns -1 with errno; it never fabricates
  a successful count. Configured/offline CPU counts (`get_nprocs_conf`), Linux
  `struct sysinfo`, memory totals and load averages are not implemented.
- BSD `sysctlbyname()` supports read-only `hw.ncpu`, `hw.model` (CPU 0's advertised
  brand), `hw.machine`, `hw.machine_arch` and `hw.byteorder`. Machine strings are
  `amd64`. Unknown names return ENOENT; writes return EPERM. Numeric MIBs,
  sysctlnametomib and kernel policy mutation are not implemented.

For size-only BSD queries, the returned size includes a string's trailing NUL.
Short buffers receive a prefix, report bytes copied and return ENOMEM. Pointer
access uses Tunix's recoverable copy helper and returns EFAULT; a failed copy may
have changed a prefix. Queries are stateless and preserve the native authorization
check, even if the adapter was loaded before confinement. Incomplete native data
returns EAGAIN. Fixed architecture responses also pass that authority gate.

The reference contracts are the [GNU processor-resource documentation](https://sourceware.org/glibc/manual/latest/html_node/Processor-Resources.html)
and the [FreeBSD sysctl manual source](https://github.com/freebsd/freebsd-src/blob/releng/14.3/lib/libc/gen/sysctl.3).
These sources inform the interface; no upstream implementation was copied.

`test-compat-observe` runs the production adapter against controlled native-query
responses under ASan/UBSan. Production process-info BIOS/UEFI tests dynamically
load it, compare both API families with native counts, test pointer/size errors,
fork into confinement and unload after quiescence. These checks qualify this
small subset, not a complete upstream utility port.

The remaining compatibility stage is a supervised read-only filesystem service
and selected /proc and /sys views. It must use fixed publication authority,
credential-filtered observations, bounded per-open snapshots and explicit peer
retirement. It must not put userspace IPC beneath VFS namespace or descriptor
locks. Full upstream source-port validation follows those views.

## Filesystem bridge integration boundary

The bridge will publish a bounded immutable directory manifest for each provider
incarnation. Lookup and enumeration use cached kernel objects. A regular-file
open obtains an immutable per-open text snapshot from the provider, then read,
pread, seek and stat use that snapshot without further IPC. There will be no
executable mapping, symlink, mutation or device authority through this bridge.

`vfs::Operations::open_unlocked` is the fallible preparation boundary after
pathname resolution/permission checking and namespace unlock, before descriptor
publication. It receives the opener's credential snapshot and retains the owning
Path. Namespace rename/detach cannot free that object while a request waits.
A failed preparation invokes normal File release and returns the reserved FD slot.
The existing `open` callback still runs under topology protection; it must not
perform service RPC. The nonfailing `opened` callback remains post-publication.

For a provider incarnation, pending requests need bounded slots, deadlines,
interruptible cancellation and non-reused request IDs. A reply after cancellation
must not complete a newer request. Provider exit detaches its mount, rejects new
requests, and wakes pending opens with an error. Already completed immutable file
snapshots remain readable, but neither an old directory nor a pending request may
silently attach to a replacement provider. Replacement publishes a new mount and
new identity. Manifest and snapshot backing remain charged until final path/file
retirement, including retained directory descriptors.

Initial views will contain public hardware inventory only. Private process data
must wait for a request-scoped kernel authorization design; the service will not
receive blanket authority to impersonate callers or read foreign argv/credentials.
Normal boot will not implicitly enable the optional compatibility provider.

The trusted backend is implemented in `kernel/fs/servicefs.cpp`, with its internal
API in `kernel/include/kernel/servicefs.hpp`. It is not yet exposed to userspace
or connected to a signed provider. Its immutable manifests admit 32 nodes, with
parents preceding children and no symlinks or writable/executable nodes. Each
instance permits eight pending opens, 32 retained snapshots of at most 64 KiB,
and eight transient reply buffers; at most eight instances may remain retained.
These are explicit bounds, not claims of a general-purpose FUSE implementation.

Open waits are interruptible with a five-second deadline. Transport copyout can
requeue the same fetched request. Replies are allocated and copied outside the
broker lock, then published only if the exact pending identity still exists.
Duplicate, cancelled and retired replies cannot affect later opens. File metadata
and SEEK_END use the description's snapshot length, while pathname metadata has
no materialized snapshot length. Completed snapshots retain their mount backing.

Kernel self-tests exercise the production backend with a kernel-thread provider:
request/requeue/reply, failed read copyout, snapshot fstat/seek/read, timeout and
late reply, queue/instance limits, provider retirement during open, retained data,
and replacement mounts with stale directory handles. This qualifies the backend
lifetime machinery, not userspace authentication, supervisor restart, or /proc/sys
format compatibility. Those integrations remain pending.

Scoped servicefs publication now forces readonly/nosuid/noexec/nodev and disallows
submounts into the immutable provider tree. Retirement closes request admission,
wakes pending opens and removes that backing's nonroot attachments from every
live namespace, including independently cloned private copies. Retirement scratch
is prepaid at instance creation; final detach can run at saturated topology
revisions and cannot fail allocation. All local topology writers are ordered by
namespace identity; transferred pins are released after exclusion. Completed
snapshots and retained directory handles preserve their original backing and
never reconnect to a replacement. A trusted namespace rooted directly at the
provider retains a closed root rather than losing its root object; the planned
userspace publication API does not permit creating such roots.

Scoped publication validation passed on the 9950X: full host tests; BIOS live
private-clone retirement/replacement/snapshot tests; required MWAITX/AUTO/masked
service execution; and AMD-Vi UEFI ext2-root mutation/persistence with clean
e2fsck. Required MWAITX used hardware waits without PAUSE fallback. Evidence:
build/servicefs-scoped-{host,final-live,service,auto,masked,root-uefi}.log.
Signed userspace transport and delegated /proc/sys publication remain next.
