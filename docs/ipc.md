# IPC architecture and contracts

Tunix provides a capability-controlled native IPC core with POSIX, BSD and
SysV interfaces over shared ownership, permission, waiting and accounting
infrastructure. Userspace services use copied messages for control and persistent
shared buffers for bulk data. BSD sockets and the socket API overlap; SysV
objects have distinct semantics and are not aliases for one universal queue.

## Mechanisms and boundaries

| Mechanism | Purpose | Design |
| --- | --- | --- |
| Native channels | Requests, replies, handle transfer | Bounded bidirectional message queues exposed as FDs |
| Shared memory | Large transfers | Stable backing objects, explicit mapping rights and sealing |
| Shared rings | Sustained service throughput | Persistent mappings, batching, bounded waits and notifications |
| Pipes and FIFOs | UNIX applications | Byte streams with atomic-write, EOF and signal semantics |
| UNIX sockets | Portable local IPC | Stream, datagram and sequenced-packet interfaces |
| Readiness | Multiplexing | poll/select, combined waits and persistent event sets |
| POSIX and SysV IPC | Portability | Separate semantic layers over common primitives |

### Opening a named FIFO

An ext4 or ext2 FIFO inode owns its name, permissions and ACL. Its live readers,
writers and pending opens retain a kernel pipe. `mkfifoat` checks namespace
access, CREATE authority and umask.

| Operation | Effect on the live pipe |
| --- | --- |
| Blocking read-only or write-only open | Wait for the opposite end outside namespace locks. |
| Nonblocking write-only open | Return `ENXIO` if there is no reader. |
| Read/write open | Join both ends immediately. |
| Unlink | Remove the name. Existing descriptions retain their pipe. |
| Last close, with no pending open | Release the buffer and its per-UID charge. |

### Duplicating a descriptor through devfs

Native devfs provides `/dev/fd/N` and the standard input/output/error aliases.
The directory exposes the caller's live numeric slots. Opening a slot duplicates
its open description under the descriptor table lock, sharing offsets and status
flags. It checks the requested access, retains the source rights ceiling, and
removes opposite-direction data and mapping rights. Ordinary namespace lookup,
nodev, confinement and mandatory close-on-exec rules apply. Redirection flags
such as truncation do not truncate a descriptor's underlying regular file.

Run `make -j32 port-test PORT=bash` and `make -j32 test-terminal-tools` for
shell streaming, and `test-ext2-index` and `test-ext2-mutation` for on-disk
interoperability. `make -j32 benchmark-pipes` measures repeated 4-KiB writes
and reads through each transport in a pinned two-vCPU UEFI guest. Select
host-appropriate `USERLAND_BENCH_VCPUS` and `USERLAND_BENCH_HELPERS`.
`JOBSERVER_TEST_MAKE=/path/to/native/make` also runs recursive GNU Make
with a shared FIFO jobserver in the guest. This measures one task alternating
writes and reads. It excludes open time, peer scheduling and storage I/O.

The first service demonstration uses an embedded userspace program and synthetic
requests. VFS operations must release ordinary VFS/VM locks before service waits;
service bootstrap must not recursively depend on the service itself.

## Authority and lifecycle

Process credentials (UID/GID, supplementary groups and authenticated peer
identity), object ownership and per-descriptor rights govern admission. Rights live on descriptor
entries, separate from shared open-file descriptions. Duplication and delegation
must not increase authority; restriction affects that descriptor and future
operations, not already-pinned operations or independently held duplicates.
Irreversible capability mode restricts global name access. Init gives
services only their needed endpoints/resources. Ordinary POSIX APIs keep their
semantics; extra restrictions come from explicit native APIs or sandbox policy.

Bound descriptors, queued bytes/messages, connections, outstanding requests and
pinned/mapped memory. Account resources through transfer and teardown. Queued
handles own references; socket cycles require explicit collection or a documented
restriction before general descriptor passing is enabled. Asynchronous internal
identities need generation checks against object/FD reuse. Kernel credentials,
not user-supplied PID fields, authenticate peers.

Closing a descriptor does not revoke other handles, existing mappings or copies.
Endpoint shutdown can reject new operations. Memory revocation requires removing
mappings and acknowledging TLB shootdowns. Begin with attenuation, shutdown and
sealing; defer general transitive revocation. PKU is not protection against an
untrusted process that can change its own PKRU. Bus-mastering userspace drivers
need IOMMU isolation before they can be treated as sandboxed.

## Messages and shared data

Copied messages provide a clear acceptance point, authenticated metadata,
bounded buffering and handle transfer. Large transfers use registered/reusable
shared buffers; include registration, synchronization and reclamation costs when
comparing them with copies. Support versioned messages with lengths/offsets,
multiple outstanding generation-safe request IDs, backpressure, deadlines,
cancellation, peer death and service restart. Timeout is not proof an operation
did not execute; cancellation does not undo completed work. A synchronous RPC
helper may wrap asynchronous channels. Scheduler handoff and priority donation
are deferred; retain the current scheduler policy.

Process-shared futexes use backing-object-plus-offset keys and owning references
across unmap/remap/fork; private keys use address-space-plus-VA identity.
Shared rings are single-producer/single-consumer per direction; use multiple queues
for concurrency. Capacity is a power of two sized to the backing, and each record
length fits in an unsigned 32-bit field. Validate indices, lengths and ownership
transitions. Shared data
remains mutable by the peer; copy security-sensitive metadata into private memory
before using it. Receiver read-only permissions do not make data immutable while
another writable alias exists. Sealing must account for all such mappings.

The native [combined event wait](service-events.md) subscribes to shared
64-bit futex keys and ordinary poll descriptors under one absolute deadline.
It supports shared event/control-FD waiting without a second discovery namespace.
The cooperative helper uses qualified brief hardware waits before kernel parking;
untrusted providers must not share writable aggregate notification metadata.

## Performance and x86 policy

Reduce crossings, copies, cache contention and wakeups first. Separate hot queue
indices by cache line, publish with acquire/release ordering, and batch operations.
Reuse the qualified, bounded [MWAITX/WAITPKG policy](synchronization.md)
followed by kernel parking. Hardware waits
do not replace the lost-wakeup protocol. Evaluate scalar and capability-gated
ERMS/FSRM copies by size. SIMD copies require measured benefit including state
cost, preserving production GPR-only rules. Do not depend on TSX or AVX-512, flush
coherent RAM unnecessarily, weaken KPTI/CET, or infer optional-feature execution from CPUID alone.

## Current implementation scope

Start with the contract for the resource your caller holds:

| Caller task | Contract |
| --- | --- |
| Open a file or use a device in confinement | [Credentials and capability mode](#credentials-and-capability-mode) |
| Exchange bytes or records and wait for readiness | [Copied transports](#copied-transports-and-readiness) and [persistent event sets](#persistent-event-sets) |
| Pass an FD or discover a service | [Descriptor transfer](#descriptor-transfer-and-native-scoped-services) and [scoped discovery](#scoped-service-discovery) |
| Connect through the filesystem | [Pathname Unix sockets](#pathname-unix-sockets) |
| Share data between cooperating processes | [Backing and futexes](#shared-backing-futex-identity-and-synchronization) and [record rings](#reusable-spsc-record-rings) |
| Use a POSIX or System V compatibility API | [Semaphore sets and typed messages](#sysv-semaphore-sets-and-typed-messages) and [named objects and attachments](#posix-named-ipc-and-sysv-shared-attachments) |

## Live shared-memory resize

Named shared objects support mapped growth/shrink and futex/event invalidation.
See the [VM contract](shared-memory.md) for ownership, partial-page behavior and
validation. Regular-file mappings follow the [file cache contract](vm-cache.md).

## References

- [Capsicum](https://man.freebsd.org/cgi/man.cgi?manpath=FreeBSD+13.3-RELEASE&query=capsicum&sektion=4)
- [UNIX-domain sockets and descriptor passing](https://man7.org/linux/man-pages/man7/unix.7.html)
- [FreeBSD kqueue](https://man.freebsd.org/cgi/man.cgi?query=kqueue&sektion=2)
- [POSIX shared memory](https://pubs.opengroup.org/onlinepubs/009695099/functions/shm_open.html)
- [POSIX semaphore sets](https://pubs.opengroup.org/onlinepubs/9799919799/functions/semget.html)

## Credentials and capability mode

All pthreads share process credentials. Fork snapshots them under a short lock;
exec commits effective and saved IDs with the new image, including authorized
set-ID transitions. Root may set IDs and supplementary groups. Unprivileged
ID changes follow saved-ID rules. The supplementary group limit is
`NGROUPS_MAX` (65,536). Permission checks take value snapshots before user
copies, allocation or blocking. See [account and group management](multi-user.md).

| Unix socket identity | When sampled | Fields |
| --- | --- | --- |
| `SO_PEERCRED` on a socket pair | Pair creation; inherited FDs retain the snapshot | PID, effective UID and effective GID |
| `SCM_CREDENTIALS` with `SO_PASSCRED` on a pathname socket | Each send, including sends from an inherited FD | Sending PID, real UID and real GID |

VFS checks search permission while walking directories, read/write access on
open, and execute permission for executable images and their interpreter. Node
ownership is explicitly stored; ext4 and ext2 import and update persistent IDs, modes and ACLs. Console
and tty nodes are 0600; null/zero remain 0666. Existing descriptors keep their
open authority after a UID change. Signal sends check caller real/effective UID
against target real/saved UID, or effective root; group sends require at least one
permitted target. Same-session SIGCONT is also permitted.

### Operations after capability entry

`tunix_cap_enter()` is irreversible and inherited.

| Resource or operation | Rule in capability mode |
| --- | --- |
| Global paths, ambient cwd, pathname exec | Denied. |
| Explicit directory FD (`openat`, `fstatat`) | Descendants only. Absolute paths and every `..` component are rejected, including within expanded symlinks. |
| Executable FD (`fexecve`) | Requires `TU_RIGHT_EXEC`, current execute permission and a permitting mount. Accepts static ELF and suppresses set-ID gains. |
| Foreign PID signals, group lookups and group mutation | Denied. |
| Existing FDs and device grants | Retain admitted rights. A UID change alone does not revoke them. |
| `tunix_device_rights_limit()` | Only attenuates the inherited mask. Removed rights block future I/O, bind, wait and ack. An owner may still unbind; admitted operations can finish. |

`O_EXEC` checks execute permission and opens with execute, stat and transfer
rights. Outside confinement, dynamic exec resolves its interpreter in the
current namespace. Scripts use pathname exec. A [worker domain](confinement.md)
can start dynamic programs using explicit interpreter and library FDs. The
domain scopes POSIX names and System V IDs independently of mount topology.
Descriptor authority and resource budgets are separate controls.

## Copied transports and readiness

### Transfer boundaries

| Transport | What the peer receives | Short or empty operation |
| --- | --- | --- |
| Pipe or live FIFO | Byte stream. Writes up to 4,096 bytes are atomic. Larger writes can interleave. | Reads can span segments. Nonblocking writes can report partial progress. |
| Native channel | A record, limited by the send budget minus its header. | A short read returns `EMSGSIZE` and leaves the record queued. Zero-byte reads and writes do nothing. |
| Unix stream socket pair | Full-duplex byte stream. | The receiver can consume a prefix. |
| Unix sequenced-packet or datagram pair | Ordered records, including empty ones. | A short receive discards the suffix. `MSG_TRUNC` reports the original size. |

Each copied local socket or channel fills its queue
up to the send budget initialized from `net.core.wmem_default` (212,992 bytes).
Unix `SO_SNDBUF` clamps the supplied hint to `net.core.wmem_max` and doubles it,
with a 4,608-byte floor. Lowering it preserves already queued bytes. A framed
record counts its header and payload against the send budget.

Unix datagram
and sequenced-packet sends allow a payload up to `SO_SNDBUF` minus 32 bytes.
Large copied records are built in private pages and published together
after the input copy succeeds. Ancillary descriptor storage is allocated only when a message carries
descriptors.

On pipes and channels, an empty nonblocking read or full nonblocking write
returns `EAGAIN`. Readers observe EOF after peer closure and queue drain.
Writing to a closed reader generates `SIGPIPE` and fails with `EPIPE`. A
failed read copyout leaves queued data intact.

### Pipe capacity and admission

| Control | Unit and effect |
| --- | --- |
| Initial capacity | 16 page slots per pipe or live FIFO. Payload frames are funded on write; a drained pipe can retain one frame for reuse. |
| `F_GETPIPE_SZ` | Report capacity in bytes. Requires descriptor STAT rights. |
| `F_SETPIPE_SZ` | Requires SETFL rights. Round up to a power-of-two page count and relocate frame references. Return `EBUSY` if occupied slots do not fit; a partially consumed head page occupies a slot. |
| `fs.pipe-user-pages-soft` | Defaults to 16,384 pages. Under pressure, new pipes start with two slots. |
| `fs.pipe-user-pages-hard` | Per-user hard page limit; zero (default) disables it. |
| `fs.pipe-max-size` | Unprivileged growth ceiling, 1 MiB by default. |

The creating real UID owns the reservation until the last endpoint retires.
Machine administrators can exceed the size and per-user policies within
the positive capacity range representable by `fcntl`.

### Copied endpoint allocation

Anonymous socket pairs, channels and scoped service connections allocate
metadata at creation, then fund page-sized queue segments as data arrives.
Consumed segments return to the shared budget, with one segment retained per
drained direction for reuse. They share a backing budget of 1/128 of managed
RAM, separate from the pathname socket budget. Closing a receiving direction
releases its final segments after any in-flight reader retires.

Pair creation reserves two unpublished slots, copies the result to the caller,
then publishes both. Failure drops references and charges. Fork excludes
unpublished reservations.

| Admission failure | Result |
| --- | --- |
| Caller has exhausted its descriptor slots | `EMFILE` |
| Pair metadata budget exhausted | `ENFILE` |
| Payload credit unavailable | `ENOBUFS` |
| Concurrent `dup2` targets a reserved slot | `EBUSY` |

### Poll and select

Readiness is a level snapshot. With an explicit zero timeout, poll/ppoll samples
each file under its descriptor pin and skips wait registration. Blocking
poll/select pins its file descriptions and subscribes before scanning. Sources coalesce wake events;
clearing before scanning and rechecking while enrolling closes the lost-wakeup
window. Unsubscription precedes pin release. Concurrent descriptor close/reuse
does not retarget or revoke an admitted poll; applications must coordinate those
operations. Every watched FD requires TU_RIGHT_POLL. Terminal readiness uses real
input publication, not a permanently readable fallback.

| Wait interface | Timeout and readiness details |
| --- | --- |
| `poll` | Negative FDs are ignored. Invalid nonnegative FDs produce `POLLNVAL` on that entry. |
| `select` | Relative microseconds; up to `FD_SETSIZE` (1,024). Invalid watched FDs yield `EBADF`. Counts ready bits across sets; EOF counts as readable. |
| `ppoll`, `pselect` | Relative nanoseconds and an optional temporary signal mask. Timeout inputs remain unchanged. |

`select` leaves its `timeval` unchanged. No current backend produces
exceptional data for `POLLPRI`.

The kernel installs the mask under the process task lock before
wait admission; pending and racing signals participate in the ordinary wait
interrupt protocol. On EINTR the temporary mask remains in effect until signal
selection, and the handler's saved context restores the original mask. If a
peer consumed the process-directed signal, return restores the mask without
turning the operation into an indefinite sigsuspend. Readiness, timeout and
error returns also restore it. Timeout inputs remain unchanged; these waits
are not restarted by SA_RESTART.

### Persistent event sets

`tunix_event_set_*` and libc's `epoll_create1`, `epoll_ctl`,
`epoll_wait` and `epoll_pwait` wrappers maintain subscriptions across waits.
Each source can queue at most one pending readiness hint per registration.
Waits inspect queued candidates, recheck their readiness and rotate still-ready
sources to the tail. An idle set performs no descriptor walk. Only a batch
with more than sixteen ready candidates needs temporary result storage. On
allocation failure, wait returns a smaller batch.

Use `tunix_event_set_wait_until` from `<tunix/event_deadline.h>` when a
service must also check timed work. Pass an absolute `CLOCK_MONOTONIC`
deadline in nanoseconds, zero to inspect or `UINT64_MAX` to wait indefinitely.
Ready events take precedence over expiry. Retrying after `EINTR` with the
original deadline preserves the remaining budget.

Packet pairs notify the opposite endpoint when new input or writable
credit becomes available. An input-only watch does not wake because the
peer read a reply. Hangup, error and retirement still cause a recheck
regardless of the requested data direction.

The process that created the set controls it in its original descriptor table.
Registrations borrow the exact source slot with POLL rights. Slot replacement,
close and removal of POLL rights retire the registration and discard queued
hints. Forked children can close inherited set descriptors and create their own.
Set descriptors close on exec. Registration storage is allocated on demand,
with one registration per descriptor in a set and a system-wide wired-memory
budget of 1/256 of managed RAM. A failed user copy leaves the event
available for retry. Recovery checks the registration version so a concurrent
MOD or slot replacement takes precedence.

| Registration mode | Caller behavior |
| --- | --- |
| Level-triggered | Still-ready registrations rotate to the tail after inspection. |
| Edge-triggered | Drain the descriptor to `EAGAIN`. Initial readiness is checked and later source notifications can coalesce. |
| One-shot | Rearm with MOD after delivery. |

The owning process can also watch an event-set FD with poll or select. A queued candidate
signals readability. The inner wait revalidates the source, so a wake may
produce an empty result. Sources must support native readiness notifications.
On Unix stream and TCP sockets, request `POLLRDHUP` or `EPOLLRDHUP` to
observe read-half shutdown. Drain any remaining bytes before handling EOF.
The peer may still be waiting for a reply. A half-close alone does not imply
`POLLHUP`. Nested persistent sets and a kqueue wrapper remain unsupported.

### Event counters

`<sys/eventfd.h>` exposes `eventfd`, `eventfd_read` and `eventfd_write`.
[GLib](gvfs.md) uses a single counter for a main-context wakeup or a
cancellation source. Duplicates and inherited descriptors share the counter.

| Operation | Result |
| --- | --- |
| Create | Initialize from an unsigned integer. Combine `EFD_CLOEXEC`, `EFD_NONBLOCK` and `EFD_SEMAPHORE` as needed. |
| Write | Add one eight-byte value. A value of `UINT64_MAX` or a different size returns `EINVAL`. |
| Read | Return eight bytes and reset the counter. In semaphore mode, return one and decrement by one. A shorter buffer returns `EINVAL`. |
| Wait | Reading zero or overflowing the maximum of `UINT64_MAX - 1` blocks. Nonblocking operations return `EAGAIN`. |
| Poll | Readable when nonzero. Writable when at least one can be added. |

The update commits before read copyout. A fault at that point consumes
the value. Counter storage is charged to the creating task.

### Vectored I/O

`readv`/`writev` submit at most IOV_MAX=1024 elements as one logical backend
operation. The kernel snapshots vector metadata, checks address/aggregate-size
overflow and pins one descriptor with its required rights. Backends retain their
normal chunking, short-transfer, atomic pipe and message-boundary contracts;
vector boundaries do not introduce separate syscalls or position reservations.
Zero-length elements are skipped. Checked payload transfers may fault after
copying a prefix; no operation promises a transactional rollback of user memory.
Eligible Internet sockets also support [vectored libc dispatch](network-direct.md);
the native syscall path remains available.
`preadv`/`pwritev` additionally require SEEK authority, preserve shared position,
and refuse nonseekable transports. See [libc APIs](libc-primitives.md#vectored-io-and-signal-aware-waits).
Signals and process retirement wake the exact registered IPC wait queue. Poll
and select return EINTR even with SA_RESTART; blocking read/write may restart.
Contended reader reservations park on a targeted queue instead of yield polling.

### Unix socket pairs

Pairs support `SOCK_NONBLOCK` and `SOCK_CLOEXEC` at creation. The
[transfer boundaries](#transfer-boundaries) above distinguish streams and records.
Stream pairs offer [direct I/O](unix-direct.md) on demand, including
across a fork and exec handoff. Packets retain kernel record queues.

| Operation or flag | Effect |
| --- | --- |
| `MSG_DONTWAIT` | Request nonblocking send or receive for this call. |
| `MSG_NOSIGNAL` | Suppress the send-side `SIGPIPE`. |
| `MSG_PEEK` | Inspect queued data without consuming it. |
| `MSG_TRUNC` on packet receive | Report original record length even when the destination is short. |
| Empty packet | An empty send queues a record. Receive can consume it; a zero-length `read` remains a no-op. |
| `shutdown(SHUT_WR)` | Half-close all duplicates of the endpoint. The peer drains queued stream bytes and observes EOF; incoming replies remain available. |
| `getsockopt` | Supports `SO_TYPE`, `SO_ERROR` and creation-time `SO_PEERCRED`. Streams also support `SO_PASSCRED`, `SO_TUNIX_DIRECT_IO` and `SO_TUNIX_STREAM_INFO`. Socket options and shutdown require `TU_RIGHT_SOCKET_CONTROL`. |

Unsupported flags return `ENOTSUP`. The socket-pair interface lacks
`MSG_WAITALL`, urgent data and socket timeouts. Datagram peer loss has
[distinct semantics](#descriptor-transfer-and-native-scoped-services).

## Copy tuning and benchmark reproduction

`make benchmark-ipc USER_TEST_CPUS=2` runs thread/process round trips through pipes
and channels at 16/64/256/4096 bytes, retaining nine warmed samples per workload,
p50/p95/p99/max and metadata under BUILD_DIR. These are virtualized round-trip
wall times, including clock-read syscall and scheduler costs; they are neither
one-way latency nor host CPU residency measurements. The same suite includes fan-in, throughput,
descriptor transfer and ring
workloads; whole-service measurements are separate.

`test-unix-sockets UNIX_SOCKET_BENCHMARK=1 USER_LTO=1 KERNEL_LTO=1` also
compares established pathname streams and stream socket pairs. Supply
`SERVICE_BENCH_VCPU_CPUS` and `SERVICE_BENCH_HELPER_CPUS` for the host topology.
The guest measures the median of seven warmed samples at each size. Each
sample transfers 4,096 messages through paired write/read calls on one task.
This isolates the established copy path from connection setup and peer
scheduling. The runner checks the common TSC and retains the affinity report.

Checked user-memory copies and ring spans use a GPR-only RAM-copy helper. It uses
REP MOVSB for FSRM, or for ERMS at 256 bytes and above; otherwise REP MOVSQ plus a
byte tail. Both forms are baseline-safe, so migration after the tuning snapshot
cannot cause an unsupported instruction. This helper accepts only nonoverlapping
validated kernel RAM, never raw user addresses or MMIO. Ring wrapping uses at
most two spans. Host tests exercise every size through a page, alignments and
protected boundaries for all tuning selections; production instruction auditing
continues to reject SIMD.

## Descriptor transfer and native scoped services

The copied-IPC interfaces support `sendmsg`/`recvmsg` with up to 1024 iovecs and
Linux's limit of 253 SCM_RIGHTS descriptors across all control records in a
single message on Unix stream, sequenced-packet and datagram sockets. Stream
sends associate the list with the first accepted data byte. A recvmsg ends
before a second list and returns the first list along with its byte.

The kernel
allocates each list to the submitted count under the socket byte budget.
Large send-control snapshots also follow `net.core.optmem_max`, which defaults
to 128 KiB.

Queued descriptors hold admitted descriptor-owner
leases, file pins and a snapshot of the sender's per-FD rights. These owners keep
last-close endpoints alive in transit; ordinary in-flight I/O pins do not. Closing
or attenuating the original FD does not revoke the admitted transfer.

Both the channel and source descriptors
require TU_RIGHT_TRANSFER when sending handles; receiving ancillary data also
requires that right on the receiving endpoint. Received FD flags are independent,
with MSG_CMSG_CLOEXEC available; shared open-file flags/offsets remain shared.

### Descriptor receive outcomes

Namespace-backed files, [PTY endpoints](pty.md), pipes, event counters,
shared memory and Internet sockets can travel through `SCM_RIGHTS`.

An ordinary anonymous socket pair can also carry another descriptor-capable
pair. This lets an existing process broker establish a channel between two
workers. Both the sending endpoint and the transferred FD still require
`TU_RIGHT_TRANSFER`. Pathname sockets, service channels and listeners cannot
carry these nested pairs. Service scopes and listeners remain nontransferable.

| Case | Queue lifetime |
| --- | --- |
| Nested send | Reserve an edge from the receiving endpoint to each queued pair before making payload visible. A cycle fails the whole send with `ENOTSUP`. |
| Peek or failed receive | Leave the edge in place until the original record is consumed. |
| Failed send, discard or consume | Remove the reserved edges and release the queue's references. Final closes drain iteratively, including long chains of unopened channels. |
| Ordinary bytes or leaf handles | Skip the graph walk and graph lock. |

For a stream that never needs to pass descriptors, include `<tunix/socket_pair.h>` and
use `socketpair(AF_UNIX, SOCK_STREAM | TU_SOCK_DATA_ONLY, 0, pair)`.
Neither endpoint can queue descriptors. Sending ancillary data through
either endpoint returns `ENOTSUP`, including after duplication or transfer.
[GVfs](gvfs.md) passes one end over D-Bus, then streams file bytes directly
between the two endpoints.

| Receive or teardown | What happens to queued references |
| --- | --- |
| `recvmsg` with room for the list | Reserve destination slots, copy payload/control/header, then publish the slots. |
| Payload or control copy fails | Drop the reservations. Keep the queued record and its references for retry. |
| Short control buffer or full FD table | Deliver the handles that fit and set `MSG_CTRUNC`. Drop the remainder when the message is consumed. |
| Plain `read` or `recv` | Consume the data and close unrequested ancillary references. |
| `MSG_PEEK` | Duplicate accepted references for the receiver and retain the queued originals. |
| Receiving endpoint closes or shuts down | Drop queued references outside transport locks. |

No table or queue spinlock spans copyout, allocation or final file release.
Unsupported ancillary messages and flags are rejected. User-supplied control
data cannot authenticate credentials.

Connected SOCK_DGRAM pairs preserve records and empty messages, support descriptor
passing, and do not interpret peer closure as stream EOF. With no queued data,
nonblocking receive remains EAGAIN; sending to the lost peer returns ECONNREFUSED
without SIGPIPE. Pathname datagrams support addressed I/O as described below.

### Pathname Unix sockets

`socket(AF_UNIX, ...)` supports datagram, stream, and sequenced-packet sockets.
Datagrams support connected and addressed sends. Stream and sequenced-packet
`listen` and `accept4` use an ordered backlog, funded on demand under the same
system memory budget. Failed accept copyout leaves the child queued. Connected
stream and sequenced-packet sockets report an immutable `SO_PEERCRED` snapshot.
Ext2 and ext4 create an ordinary socket inode subject to the caller's mount namespace,
umask and default ACL.
Destination lookup checks directory search and write access to the inode.
Capability mode blocks pathname lookup. Previously connected descriptors still
work according to their FD rights.

| Pathname operation | Result |
| --- | --- |
| Rename or unlink a bound inode | Change future lookups. Existing connections retain their original endpoint. |
| Close the bound socket | Clear its live association. The inode persists until unlink. |
| Connect to a stale socket inode | `ECONNREFUSED` |
| Open a socket inode as a regular file | `ENXIO` |

Each receiver funds queued packets on demand, including empty messages and
metadata. `SO_RCVBUF` controls its receive budget, with an initial default of
256 KiB. Socket descriptions, queued packets and allocation reservations share
a system budget of 1/128 of managed RAM. A full receiver stalls a blocking writer
or returns `EAGAIN` to a nonblocking writer. Connected writers that observe
backpressure can poll for space. Payload and ancillary copyout take place
outside queue locks, and failed copyout leaves the packet queued.

`SO_PASSCRED` returns kernel-stamped `SCM_CREDENTIALS` with the sending PID
and real UID/GID sampled at submission, including sends from inherited sockets.
Datagrams, streams and sequenced packets can carry attenuated `SCM_RIGHTS`. Applications
can pass a shared-memory descriptor and map it on both sides for direct buffer
access. For cooperating peers, initialize a `tunix_ring` in the object before
sending it with `SCM_RIGHTS`. The receiver attaches with the agreed geometry.
The ring helpers copy each record into shared storage on send and out on receive.
A blocking ring operation parks in the kernel only when it has to wait, and
publication wakes an enrolled sleeper. Any peer retaining a writable mapping
can change its contents after publication.

### Accelerating a pathname stream

A listener can offer [direct Unix stream I/O](unix-direct.md) before calling
`listen`. The [desktop buses](desktop-bus.md) use this with ordinary client
binaries. Both paths let a caller immediately reuse the source buffer after
a successful send.

| Delivery | Ownership after send | Reading |
| --- | --- | --- |
| Mediated | Kernel-owned queue spans | Copy reserved spans to the receiver's buffer. |
| Direct | Shared storage writable by the sender | Copy into private memory and validate there. |
| Descriptor transfer | The kernel retains the accepted references | A fixed stream boundary orders descriptor delivery relative to any direct bytes. |

`make test-unix-sockets` and `make test-unix-sockets-uefi` cover inode modes,
permissions, failed-copyout retry, backpressure, credentials, half-close,
shared-memory descriptor handoff, and rename/unlink/rebind on disposable disk
roots.

### Scoped service discovery

A scope is an anonymous capability namespace inherited through ordinary FD
inheritance. Names are single components of 1–255 bytes with no slash.
Capability mode permits these explicit-handle operations.

| API | Handle and authority | Effect |
| --- | --- | --- |
| `tunix_service_scope` | New anonymous scope | Create a namespace independent of filesystem paths. |
| `tunix_service_listen` | WRITE on scope | Publish a name and create its listener. |
| `tunix_service_connect` | LOOKUP on scope | Connect to a published listener. |
| `tunix_service_accept` | READ on listener | Accept a queued connection. Listener `O_NONBLOCK` controls waiting; accept flags apply to the new endpoint. |

Scopes hold weak listener-name references under their lock. Listeners retain
their scope; lookup pins a separate listener reference before unlocking. Closing
the final listener file removes its name, marks it closed, wakes pending connects
and releases pending server endpoints. Names may then be reused without retargeting
old connections. Pending connections own endpoint references, and accept reserves
the head across FD installation. Listener polling reports queued connections.
Listener and connector creation-time identities authenticate opposite ends of an
accepted connection. No scope/queue/table lock spans allocation or final release.

Scopes, directory descriptors and listener names allocate on demand. Ordinary
and controlled discovery use separate managed-RAM byte budgets for their live
metadata. Descriptor creation also follows the caller's `RLIMIT_NOFILE`.
Pending endpoints are linked in arrival order and consume copied-transport
memory as connections arrive. The requested listener backlog is clamped at
creation by `net.core.somaxconn` (4,096 by default, with at least one pending
connection allowed). Backlog-full nonblocking connects return EAGAIN; blocking
connects and accepts park on an interruptible event queue.
Scope/listener descriptors remain nontransferable through SCM_RIGHTS for now.

The embedded init regression forks a confined four-worker synthetic service,
exercises concurrent versioned requests with generation/request IDs, authenticates
peers, kills the service with an accepted request incomplete, checks old-connection
closure/name removal, then starts and contacts a new generation. This demonstrates
transport recovery, not exactly-once execution or automatic replay of uncertain
requests. Last-thread retirement releases the process's
file-table reference before publishing waitable exit status, so zombies do not
retain service names or queued IPC resources merely through internal metadata pins.

## Shared backing, futex identity and synchronization

`tunix_shm_create` creates fixed-size page-aligned nonexecutable shared objects;
`mmap(MAP_SHARED)` maps them at independent addresses. Frames populate on demand,
are owned by the object, and are retained independently by page tables. Fork keeps
shared mappings shared; private mappings retain COW behavior. File close does not
remove mappings. Native objects reserve extent pages and object storage at
creation, and return the reservation when the last reference is released.
`vm.wired_shm_system_limit` and `vm.wired_shm_uid_limit` control admission.
Zero selects RAM-derived defaults of 1/16 of managed pages system-wide and
1/64 per creator real UID. `vm.wired_shm_pages_used` and
`vm.wired_shm_objects` report current reservations. Lowering a budget
affects new admission and growth. Descriptor limits still apply.

The fixed-size native API shares this backing policy with signed services and
NIC queues. Directional queue components share a backing only when their write
authority is identical.

### Mapping rights and seals

| Action | Lifetime rule |
| --- | --- |
| Map shared memory | Descriptor MAP_READ/MAP_WRITE rights set the maximum protection. On x86 write requires read. |
| `mprotect` | Cannot exceed the admitted maximum or grant execute access. |
| Add a WRITE seal | Requires write authority and fails while any write-capable mapping exists, including forked, split or temporarily read-protected aliases. Subsequent read-only mappings cannot gain write access. |
| Add a SEAL seal | Prevent further seals. |
| Pass the FD | `SCM_RIGHTS` can delegate attenuated mapping rights. Existing mappings keep their admitted maximum. |

### Futex identity and synchronization

Non-private futex keys use an owning backing-object reference and byte offset;
private keys retain address-space/VA identity. A shared waiter keeps the original
object alive even if its admitting VA is unmapped and reused. Aliases in another
process can wake it. Native aligned WAIT64 operations compare a full 64-bit event
counter, using the ordinary wake operation; they prevent the practical 32-bit
sequence ABA hazard in shared condition/ring notifications. Predicate reads remain
nonfaulting and queue locks never span memory population or object reclamation.
VM lock order extends topology -> space page domain -> object page domain -> frame
bucket; seal metadata uses a separate short lock and never acquires topology.

Mutex/condition/RW attributes now accept PROCESS_SHARED; unnamed semaphores accept
nonzero pshared. Objects must actually reside in shared backing for cross-process
parking. Owner checks use kernel TIDs from the current TCB, so fork cannot duplicate
an owner's identity. Private condition variables retain their precise stack-node
queues. Shared conditions use mapping-independent counters, a shared metadata lock
and 64-bit futex events; wakeups may be spurious, so predicates require loops.
Shared synchronization state uses mapping-independent IDs and counters.
Robust mutexes recover from owner death, and shared condition and semaphore
waits support deferred cancellation. Priority inheritance remains deferred.
See [userspace threading](pthread-runtime.md#thread-runtime).

## Reusable SPSC record rings

`<tunix/ring.h>` exposes fixed-slot rings over caller-owned shared mappings.
Each direction has exactly one producer and one consumer; multiple workers use
separate rings. Each process keeps trusted capacity/stride/payload bounds in its
private view. Shared metadata never supplies an address or allocation size.
Indices and payload lengths are validated before access; corrupt metadata returns
EIO. A received record is copied into private storage before the caller interprets
it, though a hostile peer may still alter the content during the copy.

Producer/consumer cursors occupy separate cache lines. Acquire/release publication,
a 64-bit event and an enrollment/recheck protocol close lost-wakeup windows;
publication issues a futex wake only when a peer may be parked. Capacity is a power
of two so unsigned counter wrap preserves slot order. Operations support DONTWAIT,
absolute monotonic deadlines, backpressure and directional closure. Short reads
leave records queued. A dead process cannot publish closure: applications must use
service/control-channel lifetime and bounded deadlines for crash recovery.
Concurrent unmap, reinitialization, multiple producers/consumers or overlapping
application buffers and ring storage violate the API contract.

Ring copy tuning uses baseline-safe REP forms, selected using ERMS/FSRM capability
bits. `make benchmark-ipc` now includes thread/process shared-ring round trips with
PARK, PAUSE and AUTO waits alongside copied pipe/channel workloads. Setup, mapped
bytes, cleanup and parent-side wait/wake/hardware-attempt counters are reported;
these counters are not whole-system syscall counts or host CPU residency.
Batch throughput, fan-in and regression scope are described in the validation
section.

## SysV semaphore sets and typed messages

The compatibility slice adds `semget`/`semop`/`semctl` and
`msgget`/`msgsnd`/`msgrcv`/`msgctl` with native public layouts in `<sys/sem.h>`
and `<sys/msg.h>`. These are separate namespaces and semantic implementations.
Both use generation-safe positive IDs, owner/creator credentials and mode
checks. Objects persist until IPC_RMID. Capability mode denies these ambient-ID
APIs. No ID is reused on counter wrap. See the
[System V admission controls](ipc-sizing.md#posix-and-system-v-ipc-sizing) for sizing and
tunable defaults.

### Semaphore operations

`semop` evaluates the array in order, including repeated references to the
same member. All operations commit together. If any operation must wait, the
set retains its original values.

| `sem_op` | Required permission | Condition and effect |
| --- | --- | --- |
| Positive | Alter | Add the operand to the value. |
| Zero | Read | Wait until the value is zero. Leave it unchanged. |
| Negative | Alter | Wait until the value covers the magnitude, then subtract it. |

A mixed array needs both permissions when it contains both zero waits and
changes. A blocking operation with `IPC_NOWAIT` returns `EAGAIN`. A waiter
interrupted by a signal receives `EINTR`; removing the set wakes waiters with
`EIDRM`. Wake order is unspecified. Tunix has no timed `semop` extension.

### Semaphore control commands

| `semctl` command | Access | Result or effect |
| --- | --- | --- |
| `GETVAL`, `GETALL` | Read | Read one member's value or all values in member order. |
| `GETPID` | Read | Return the PID recorded for the last operation on the member. |
| `GETNCNT` | Read | Count waiters blocked on an increase in this member's value. |
| `GETZCNT` | Read | Count waiters waiting for this member to reach zero. |
| `SETVAL`, `SETALL` | Alter | Set one or all values and clear outstanding undo adjustments for the affected members. Values outside 0–32767 return `ERANGE`. |
| `IPC_STAT` | Read | Read the permission record and member count. |
| `IPC_SET` | Owner, creator or root | Update UID, GID and mode. An unprivileged caller must retain the UID and may change the GID only to a group it belongs to. |
| `IPC_RMID` | Owner, creator or root | Withdraw the set and wake its waiters. |

**Undo lifetime.** `SEM_UNDO` adjustments belong to the process. Fork gives
the child an empty undo history; exec preserves the caller's history. At
last-thread retirement, the kernel applies adjustments before publishing exit
status and clamps the resulting values to 0–32767. It allocates undo rows on
demand outside the set lock, charges the metadata budget and pins the process
incarnation so a reused PID cannot inherit an adjustment.

### Typed message selection

| `msgrcv` selector | Message returned |
| --- | --- |
| Zero | Oldest queued message. |
| Positive | Oldest message with exactly that type. |
| Negative | Oldest message of the lowest type at or below the selector's magnitude. |

Queues allocate storage per message. The byte limit also bounds the record
count, including empty messages. Send copies the type and payload before
enqueue. Receive reserves the selected message through checked copyout.
A short buffer returns `E2BIG` and leaves the message queued unless the caller
requests truncation with `MSG_NOERROR`. A copy fault returns `EFAULT` without
consuming the message. Removal wakes waiters with `EIDRM`; active operations
retain references to any withdrawn queue or message they still need.

IPC_STAT time fields remain zero; RTC-backed CLOCK_REALTIME is not integrated here;
boot-relative seconds are not substituted for epoch timestamps. These APIs do not
claim complete XSI conformance. Named POSIX objects and SysV shared attachments
have their own limits below.

## POSIX named IPC and SysV shared attachments

### POSIX message queues

| Operation | Contract |
| --- | --- |
| `mq_open` | Names are `/name`, at most 255 bytes after the slash. Creation records UID/GID and umask-filtered mode. Lookup checks access. Descriptors start CLOEXEC and retain admitted authority across UID changes. |
| `mq_send`, `mq_receive` | Highest priority first (0–32767), FIFO within a priority. Empty messages are valid. Receive needs a buffer of at least `mq_msgsize`; failed payload or priority copyout leaves the record queued. |
| Timed send/receive | Standard calls use absolute `CLOCK_REALTIME` deadlines. `mq_clocksend` and `mq_clockreceive` also accept `CLOCK_MONOTONIC`. |
| `mq_getattr`, `mq_setattr` | Open-description `O_NONBLOCK` is shared across dup/fork. `F_SETFL` and `mq_setattr` serialize flag updates with old-attribute copyout outside table spinlocks. Descriptors support poll/select. |
| `mq_unlink` | Owner/root removes the name. Open descriptions and blocked operations retain the queue. Reusing the name creates a separate queue. |
| `mq_close` | Release the description and retire applicable notification registration. |

See [queue defaults and limits](ipc-sizing.md#posix-and-system-v-ipc-sizing).
One process-owned `mq_notify` registration can be armed per queue. A waiting
receiver takes precedence and leaves it armed. Otherwise the next
empty-to-nonempty transition consumes the registration:

| Notification | Delivery |
| --- | --- |
| `SIGEV_NONE` | Consume the registration silently. |
| `SIGEV_SIGNAL` | Deliver `SI_MESGQ` with the supplied payload, using storage reserved at registration. |
| `SIGEV_THREAD` | Use the [process-local timer callback mechanism](process-limits.md#process-interval-timers). |

Explicit removal, close and owner exec/exit retire registrations.

### Named shared memory and named semaphores

| Lifetime point | Named shared memory | Named semaphore |
| --- | --- | --- |
| Create/open | `shm_open` returns a CLOEXEC FD. A new object has length zero; read-only or read/write admission bounds later mappings. | `sem_open` publishes initialized shared storage. Libc caches by object identity, so repeated opens return the same pointer until matching closes. |
| Use | `ftruncate` sizes the object. Pageable backing acquires sparse page slots on fault. | Mapped semaphore operations bypass the namespace lock. Fork inherits the mappings and reference counts; libc repairs its private cache lock in the child. |
| Unlink | `shm_unlink` removes the name. Existing FDs and mappings still refer to the original object. | `sem_unlink` removes the name. Existing opens retain their semaphore; `sem_close` releases a caller's reference. |

Names occupy separate domains in a demand-allocated registry. Creation uses the
inherited process umask and a sleeping namespace transaction. Capability mode
denies ambient name access; existing FDs and mappings remain usable.

Live named-object resizing is implemented: ftruncate and O_TRUNC invalidate
mapped aliases with completed TLB shootdowns, preserve VA reservations and zero
newly exposed bytes on regrowth. Named objects may map beyond current EOF; whole
pages beyond EOF generate SIGBUS/BUS_ADRERR. Truncated futex/event words wake
with EFAULT and cannot reconnect after regrowth. Fixed native objects and SysV
segments retain their existing contracts. See [shared-memory resize](shared-memory.md)
for partial-page semantics, admission barriers, error precedence and qualification.
Shared-object retirement remains independent of name and descriptor life.

### System V shared-memory attachments

| Operation or event | Attachment or identity rule |
| --- | --- |
| `shmget`, `ftok` | Segments use the shared backing implementation. `ftok` truncates project, device and inode identifiers; keys can collide. |
| `shmat` | Allocate an attachment record in the address space. `SHM_RND` rounds the address down to a 4-KiB boundary. Explicit addresses never replace live regions. A read-only attachment cannot gain write access via `mprotect`. |
| Fork or `CLONE_VM` | Ordinary fork copies attachments. Processes sharing an address space share its attachment table. |
| `shmdt`, unmap or address-space teardown | Detach on explicit detach, whole-range unmap, exec or last space release. Partial unmap returns `EINVAL`, preserving one extent for later detach. |
| `IPC_RMID` | Remove the key immediately. An attached segment keeps its marked ID until the final detach. New attaches fail with `EIDRM`; an already admitted attach may finish. Key reuse cannot redirect old mappings. |
| `IPC_STAT` | Can inspect a marked ID until final detach. Timestamps remain zero. `shm_lpid` records the last successful explicit attach; detach at exec or exit does not update it. |

Remap, executable attachments, locking and huge-page requests are unsupported.

## Validation and benchmark scope

The userspace suite requires markers for descriptor rollback, quota recovery,
service crash/restart, shared futex unmap/remap, seals, cross-VA synchronization,
malformed rings, SysV undo/atomic operations, typed messages, priority queues,
named objects and attachment retirement. Mapping/resize races, named-semaphore
fork repair and read-only sealing authority are also covered. Retain production
boot, GPR, host sanitizer and relevant clock/xstate/CET regressions. Passing this
bounded subset is not full POSIX/XSI conformance.

`benchmark-ipc` retains 41 latency workloads, six process throughput workloads
and nine four-producer fan-in samples, with source/image/QEMU metadata. Fan-in
checks per-producer order/integrity and reports p50/p95/p99 and producer completion
spread. Descriptor passing includes receive installation/close before acknowledgment.
Throughput amortizes notification over 1024 messages; scheduled-time/wait counters
cover the parent only. Setup and cleanup remain separate from cache-resident
steady-state data transfer. Use two vCPUs and sequential runs on the N100.

Current AUTO policy is defined by [synchronization](synchronization.md), including
the WAITPKG mutex/RW exception. Unavailable backends do not count as execution.
