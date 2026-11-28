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

The supervised filesystem provider below complements the loadable source adapter.
It is an explicit opt-in; normal boot does not mount compatibility trees.

## Filesystem bridge integration boundary

The bridge publishes a bounded immutable directory manifest for each provider
incarnation. Lookup and enumeration use cached kernel objects. A regular-file
open obtains an immutable per-open text snapshot from the provider, then read,
pread, seek and stat use that snapshot without further IPC. There is no
executable mapping, symlink, mutation or device authority through this bridge.

`vfs::Operations::open_unlocked` is the fallible preparation boundary after
pathname resolution/permission checking and namespace unlock, before descriptor
publication. It receives the opener's credential snapshot and retains the owning
Path. Namespace rename/detach cannot free that object while a request waits.
A failed preparation invokes normal File release and returns the reserved FD slot.
The existing `open` callback still runs under topology protection; it must not
perform service RPC. The nonfailing `opened` callback remains post-publication.

For a provider incarnation, pending requests need resource accounting, deadlines,
interruptible cancellation and non-reused request IDs. A reply after cancellation
must not complete a newer request. Provider exit detaches its mount, rejects new
requests, and wakes pending opens with an error. Already completed immutable file
snapshots remain readable, but neither an old directory nor a pending request may
silently attach to a replacement provider. Replacement publishes a new mount and
new identity. Manifest and snapshot backing remain charged until final path/file
retirement, including retained directory descriptors.

Views contain public CPU inventory/accounting and static kernel identity only. Private process data
must wait for a request-scoped kernel authorization design; the service does not
receive blanket authority to impersonate callers or read foreign argv/credentials.

The trusted backend lives in `kernel/fs/servicefs.cpp` and the signed broker in
`kernel/fs/compatibility.cpp`. Immutable manifests allocate one record per
entry. Parents precede children, and symlinks and writable or executable
entries are unsupported. Pending opens use their caller's kernel stack and an
index keyed by request identity. Snapshot objects and payloads charge the kernel
metadata budget by bytes. The provider grows its formatting buffer with the
output, and the kernel copies each accepted reply directly into its snapshot
backing. Up to eight filesystem instances may remain retained.

Open waits are interruptible with a five-second deadline. Transport copyout can
requeue the same fetched request. Replies are allocated and copied outside the
broker lock, then published only if the exact pending identity still exists.
Allocation pressure fails the affected open with ENOMEM and leaves the service
available for later requests.
Duplicate, cancelled and retired replies cannot affect later opens. File metadata
and SEEK_END use the description's snapshot length, while pathname metadata has
no materialized snapshot length. Completed snapshots retain their mount backing.

Kernel self-tests exercise the production backend with a kernel-thread provider:
request/requeue/reply, failed read copyout, snapshot fstat/seek/read, timeout and
late reply, manifest and concurrent-open growth, provider retirement during open, retained data,
and replacement mounts with stale directory handles. The separate signed-provider tests below cover authentication, restart and the
selected formats.

Scoped servicefs publication now forces readonly/nosuid/noexec/nodev and disallows
submounts into the immutable provider tree. Retirement closes request admission,
wakes pending opens and removes that backing's nonroot attachments from every
live namespace, including independently cloned private copies. Detached records
carry the batch of transferred pins. Final detach can run at saturated topology
revisions and allocates nothing. All local topology writers are ordered by
namespace identity; transferred pins are released after exclusion. Completed
snapshots and retained directory handles preserve their original backing and
never reconnect to a replacement. A trusted namespace rooted directly at the
provider retains a closed root rather than losing its root object; the
userspace publication API does not permit creating such roots.

Scoped publication validation passed on the 9950X: full host tests; BIOS live
private-clone retirement/replacement/snapshot tests; required MWAITX/AUTO/masked
service execution; and AMD-Vi UEFI ext2-root mutation/persistence with clean
e2fsck. Required MWAITX used hardware waits without PAUSE fallback. Evidence:
build/servicefs-scoped-{host,final-live,service,auto,masked,root-uefi}.log.
Signed transport and delegated publication are described below.

## Signed provider and opt-in views

On normal boots (including `make demo` and `make run`), init starts
role 6, `compat-srv`, with fixed uid/gid 5, no device grants and no authority
to mount arbitrary backends. The root console shell inherits its controlled
connection directory in FD 4, named by `TUNIX_COMPAT_FD`. Neither the shell nor
init changes namespace automatically. For example:

```sh
compat-run sysctl -n kernel.ostype
compat-run cat /proc/cpuinfo
compat-run sh
```

`compat-run` clones and isolates the caller's topology, obtains the fixed pair of
service mounts through `tunix_namespace_compat(scope)`, enters the returned view,
and execs the requested program. Exec preserves that view. Other processes keep
their original topology; ordinary filesystem backing remains shared. Threads must
quiesce before entry, as for all native namespace switches. Root can reuse the delegated directory for nested views.
A non-root process needs an approved `compat-view` grant to create a view,
even if it receives a copy of root's directory FD. For example, enroll
`/bin/compat-run` with fixed arguments for the desired command and start it
with `profile-run`. Its child program retains the selected view across exec.
See [capability profiles](capability-profiles.md) for enrollment. Numeric namespace IDs and
environment strings alone convey no authority. Capability mode refuses the factory.

The factory is a fixed provider/subtree delegation, not a generic mount manager.
It can publish only `/proc` and `/sys` into an unpublished isolated copy, with
readonly/nosuid/noexec/nodev. Existing attachments from this provider are replaced
only in that copy. It cannot select arbitrary providers or mount into another
process's namespace. Namespace inspect/copy/join handles have separate attenuable
rights and mandatory CLOEXEC. Private Linux process metadata remains out of scope.

| Path | Implemented contents |
| --- | --- |
| `/proc/cpuinfo` | CPU number, advertised vendor ID, APIC ID |
| `/proc/stat` | Aggregate and per-CPU user/kernel/idle/IRQ time in USER_HZ=100 |
| `/proc/uptime` | Native monotonic uptime and summed CPU idle time, hundredths |
| `/proc/sys/kernel/ostype` | `Tunix` |
| `/sys/devices/system/cpu/{online,present,possible}` | Current contiguous boot CPU set; no hotplug |

Unsupported stat buckets (nice/iowait/softirq/steal/guest) are zero placeholders,
not separately measured Linux counters. Tunix attributes all user work to user
and IRQ work to irq. Invalid mode samples return EAGAIN; aggregate overflow returns
EOVERFLOW. No memory totals, load averages, private argv or fabricated Linux CPU
flags are supplied. This is a deliberately selected source-compatibility subset.
BusyBox's upstream `sysctl` reads these files unchanged; writes fail EROFS.

The broker permits four live publication families, two filesystem instances each.
The global servicefs retained-instance limit is eight, including old snapshots;
retained backing can therefore prevent a new family even after its mounts retire.
The compatibility role ceiling permits two retained process incarnations so one
explicit restart can coexist with old snapshots. Each instance holds its provider
process pin and filesystem budget charge until final backing reclamation. New
publication may fail ENOSPC (family slots) or ENOMEM (retained backing/resources).
No unbounded retry or automatic restart hides these limits.

ENROLL/FETCH/REPLY require the exact active signed role and image incarnation.
FETCH exposes only a public key and non-recycled instance/request IDs; it does
not delegate caller credentials. Failed copyout requeues the exact request.
Reply-staging bytes remain charged through identity revalidation.
The 20 ms fetch deadline allows supervision polling; individual opens retain their
five-second interruptible deadline. Provider death removes its attachments across
private clones, closes old directories with EIO and preserves completed snapshots.
Explicit supervisor restart retargets only its connection directory; consumers
request fresh views, and stale paths never retarget.

Fresh ext2 roots include the anchors, launcher, provider and BusyBox `sysctl`.
Existing root disks are deliberately preserved. For an older root, create `/proc`
and `/sys` directories explicitly, then use `/recovery/bin/compat-run` with
`/recovery/bin/sysctl` (or copy the desired commands into `/bin`). Controlled launch
uses the build-authenticated embedded provider, not an untrusted disk replacement.

Validation targets: `test-compatibility-service[-uefi]` checks unsigned/ordinary-FD
refusal, confinement, quota/reclaim, launcher exec, upstream sysctl, private-clone
retirement, SIGKILL/restart and retained snapshots. `test-compatibility-root[-uefi]`
also verifies shared ext2 writes, installed commands and clean filesystem recovery.
Host signing/policy/instance tests cover role binding and retained budget charges.
The normal userspace suite covers servicefs cancellation/copy failures/late replies
and namespace rights, FD transfer, single-task entry, fork/exec and propagation.

Final 9950X KVM validation passed: full host suite, BIOS/UEFI signed-provider
checks, BIOS/UEFI ext2-root and real keyboard-driven launcher checks, normal
userspace self-tests, required MWAITX/AUTO/masked service execution, and UEFI
privileged ext2 exec. Required MWAITX recorded hardware attempts with zero PAUSE
fallback. Root fixtures retained persistent writes and passed e2fsck after the
bounded VM run. Evidence is under `build/compat-final-*.log` and
`build/compatibility-root/results`. These are functional emulator results, not
physical N100 qualification or throughput measurements.
