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

Anonymous channels/socketpair and scoped discovery are implemented. Ext2 named FIFOs use the same kernel byte-stream transport as anonymous
pipes. The inode stores the name, permissions and ACL. Its buffer exists
only while a reader, writer or opening process holds the inode open.
`mkfifoat` uses ordinary namespace, CREATE-right and umask checks.
A blocking open waits for its peer outside namespace locks. Nonblocking
write-only open requires a reader (`ENXIO`), and read/write open joins both
ends immediately. Unlink removes the name while existing descriptions retain
the stream. The last close releases the buffer and per-UID charge.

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
with a shared FIFO jobserver in the guest. On a 9950X with same-LLC vCPUs
1/2 and full LTO, median elapsed time for 4 MiB was 2.22 ms for an anonymous
pipe and 2.19 ms for a FIFO over five runs. This measures one task alternating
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

The native [combined event wait](service-events.md) subscribes to one shared
64-bit futex key and ordinary poll descriptors under one absolute deadline.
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

The implemented bounded subset now covers FD authority and credentials, channels,
pipes/readiness, UNIX stream/packet/datagram pairs, restricted descriptor passing,
scoped native discovery and service recovery, shared backing/seals/futexes,
process-shared synchronization, SPSC rings, POSIX named shared memory/semaphores/
priority queues, and SysV shared attachments/typed messages/atomic semaphore sets
with SEM_UNDO. Later sections define each acceptance point, quota and limit.

The [pathname socket layer](#pathname-unix-sockets) uses the mutable VFS.
POSIX/XSI and Linux compatibility remain partial. General endpoint transfer
remains follow-up work.
Capability mode is explicit, inherited descriptors retain authority, and closing
one handle does not revoke independently held references or mappings.

## Live shared-memory resize

Named shared objects support mapped growth/shrink and futex/event invalidation.
See the [VM contract](shared-memory.md) for ownership, partial-page behavior and
validation; this does not implement general file-backed writable mappings.

## References

- [Capsicum](https://man.freebsd.org/cgi/man.cgi?manpath=FreeBSD+13.3-RELEASE&query=capsicum&sektion=4)
- [UNIX-domain sockets and descriptor passing](https://man7.org/linux/man-pages/man7/unix.7.html)
- [FreeBSD kqueue](https://man.freebsd.org/cgi/man.cgi?query=kqueue&sektion=2)
- [POSIX shared memory](https://pubs.opengroup.org/onlinepubs/009695099/functions/shm_open.html)
- [POSIX semaphore sets](https://pubs.opengroup.org/onlinepubs/9799919799/functions/semget.html)

## Credentials and capability mode

Credentials are process-wide (all pthreads share them), copied under a short
lock at fork, and retained across exec. Real/effective/saved UID/GID, setuid/setgid,
seteuid/setegid, setres/getres IDs and up to 16 supplementary groups are supported.
UID 0 may set identities/groups; unprivileged changes obey saved-ID rules. Exec
commits effective/saved IDs with the image, including authorized set-ID
transitions. Sessions are implemented; persistent account databases and user
namespaces remain unsupported. Permission checks use value snapshots;
no credential lock spans user copies, allocation or blocking. The existing native
siginfo structure still has no si_uid member; peer credentials for IPC remain to
be defined with the transport ABI.

VFS checks search permission while walking directories, read/write access on
open, and execute permission for executable images and their interpreter. Node
ownership is explicitly stored; ext2 imports and updates persistent IDs/modes/ACLs. Console
and tty nodes are 0600; null/zero remain 0666. Existing descriptors keep their
open authority after a UID change. Signal sends check caller real/effective UID
against target real/saved UID, or effective root; group sends require at least one
permitted target. Same-session SIGCONT is also permitted.

`tunix_cap_enter()` is irreversible and inherited. Global path APIs, ambient cwd,
path-based exec, foreign PID signals/group lookups and group mutation are denied.
Explicit-directory openat/fstatat can traverse descendants but reject absolute
paths and every `..` component, including within each expanded symlink target.
`fexecve` requires TU_RIGHT_EXEC and applies current execute permissions and
the retained mount policy to the descriptor's image. In capability mode it
accepts static ELF images and suppresses set-ID privilege gains. Dynamic ELF
execution outside capability mode resolves its interpreter through the current
namespace. Script execution uses the pathname exec API. `O_EXEC` opens a
descriptor with execute, stat and descriptor-transfer authority after checking
execute permission. Existing descriptors and explicit device grants remain
usable. `tunix_device_rights_limit()` only reduces
the inherited device mask; UID changes do not implicitly revoke granted devices.
Dropping that mask blocks later I/O/bind/wait/ack admission, but unbind may release
an owned binding. Already-admitted operations may finish, as with FD attenuation.
This is authority confinement, not protection against resource exhaustion or
against peers with whom the process deliberately shares writable memory.

## Copied transports and readiness

`pipe`/`pipe2`, native `tunix_channel_pair`, `poll` and `select` are implemented.
Pipes are byte streams with 4096-byte atomic writes; larger writes may interleave
and nonblocking writes may return partial progress. Native channels preserve
records up to the send budget minus the record header. A short channel read
returns EMSGSIZE without consuming the record.
A byte-stream read can consume the entire queued prefix in one call, including
across multiple segments. Each copied local socket or channel fills its queue
up to the send budget initialized from `net.core.wmem_default` (212,992 bytes).
Unix `SO_SNDBUF` clamps the supplied hint to `net.core.wmem_max` and doubles it,
with a 4,608-byte floor. Lowering it preserves already queued bytes. A framed
record counts its header and payload against the send budget. Unix datagram
and sequenced-packet sends allow a payload up to `SO_SNDBUF` minus 32 bytes.
Large copied records are built in private pages and published together
after the input copy succeeds. Ancillary descriptor storage is allocated only when a message carries
descriptors. Zero-byte
native channel read/write is a no-op. Empty/full nonblocking operations return
EAGAIN; drained peer closure yields EOF, and writes to a closed reader generate
SIGPIPE/EPIPE. Failed read copyout leaves queued data intact.

Anonymous pipes and live named FIFOs default to 16 page slots. The kernel
allocates payload frames as writes arrive and releases consumed frames back
to its frame cache, with one retained frame for reuse. `F_GETPIPE_SZ` reports
capacity, and `F_SETPIPE_SZ` rounds requests up to a power-of-two page count.
Resizing relocates frame references and returns EBUSY if the occupied slots
cannot fit. A partially read head page still occupies a slot.

The creating real UID owns the reservation until the last endpoint retires.
`fs.pipe-user-pages-soft` defaults to 16,384 pages and reduces new pipes to two
slots under pressure. `fs.pipe-user-pages-hard` defaults to zero (disabled).
Unprivileged growth also follows `fs.pipe-max-size`, which defaults to 1 MiB.
Machine administrators bypass those policies within the positive capacity
range representable by `fcntl`. Tunix requires descriptor STAT rights to
inspect sizing and SETFL rights to change it.

Anonymous socket pairs, channels and scoped service connections allocate
metadata at creation, then fund page-sized queue segments as data arrives.
Consumed segments return to the shared budget, with one segment retained per
drained direction for reuse. They share a backing budget of 1/128 of managed
RAM, separate from the pathname socket budget. Closing a receiving direction
releases its final segments after any in-flight reader retires. Descriptor exhaustion returns
EMFILE, exhausted pair-metadata credit returns ENFILE, and missing payload
credit returns ENOBUFS. Pair creation reserves two unpublished slots, copies
the result, then publishes both. Failed creation drops all references and
charges. Concurrent fork excludes unpublished reservations and targeted dup2
returns EBUSY.

Readiness is a level snapshot. With an explicit zero timeout, poll/ppoll samples
each file under its descriptor pin and skips wait registration. Blocking
poll/select pins its file descriptions and subscribes before scanning. Sources coalesce wake events;
clearing before scanning and rechecking while enrolling closes the lost-wakeup
window. Unsubscription precedes pin release. Concurrent descriptor close/reuse
does not retarget or revoke an admitted poll; applications must coordinate those
operations. Every watched FD requires TU_RIGHT_POLL. Terminal readiness uses real
input publication, not a permanently readable fallback. Invalid nonnegative FDs
produce POLLNVAL in poll and EBADF in select; negative poll FDs are ignored.

`select` supports up to FD_SETSIZE=1024 with microsecond relative timeouts. It
leaves timeval unchanged, counts ready bits across sets, and reports EOF as read
readiness. POLLPRI is defined, but no current backend produces exceptional data.
`pselect` and `ppoll` add nanosecond relative timeouts and optional temporary
signal masks. The kernel installs the mask under the process task lock before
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

The process that created the set controls it in its original descriptor table.
Registrations borrow the exact source slot with POLL rights. Slot replacement,
close and removal of POLL rights retire the registration and discard queued
hints. Forked children can close inherited set descriptors and create their own.
Set descriptors close on exec. Registration storage is allocated on demand,
with one registration per descriptor in a set and a system-wide wired-memory
budget of 1/256 of managed RAM. A failed user copy leaves the event
available for retry. Recovery checks the registration version so a concurrent
MOD or slot replacement takes precedence.

A source must provide native readiness notifications. Edge subscribers get an
initial readiness check and subsequent source notifications. They drain the
descriptor to EAGAIN because notifications can coalesce. One-shot delivery
disarms the registration until MOD rearms it. Nested readiness sets, RDHUP and a
kqueue wrapper remain follow-up work.

`readv`/`writev` submit at most IOV_MAX=1024 elements as one logical backend
operation. The kernel snapshots vector metadata, checks address/aggregate-size
overflow and pins one descriptor with its required rights. Backends retain their
normal chunking, short-transfer, atomic pipe and message-boundary contracts;
vector boundaries do not introduce separate syscalls or position reservations.
Zero-length elements are skipped. Checked payload transfers may fault after
copying a prefix; no operation promises a transactional rollback of user memory.
Vectored operations currently use the kernel path, including service-backed FDs.
`preadv`/`pwritev` additionally require SEEK authority, preserve shared position,
and refuse nonseekable transports. See [libc APIs](libc-primitives.md#vectored-io-and-signal-aware-waits).
Signals and process retirement wake the exact registered IPC wait queue. Poll
and select return EINTR even with SA_RESTART; blocking read/write may restart.
Contended reader reservations park on a targeted queue instead of yield polling.

`socketpair(AF_UNIX, SOCK_STREAM, 0, ...)` provides full-duplex byte streams;
SOCK_SEQPACKET provides ordered records including empty messages. Both support
SOCK_NONBLOCK/CLOEXEC, shutdown and getsockopt for SO_TYPE, SO_ERROR and SO_PEERCRED.
`send`/`recv` support MSG_DONTWAIT, sending with MSG_NOSIGNAL, and receiving with
MSG_PEEK/MSG_TRUNC. A short packet receive discards the suffix; MSG_TRUNC returns
the original record size. Empty packet writes enqueue a record and recv consumes
it. Zero-length read remains a no-op. Unsupported flags return ENOTSUP; these
interfaces do not yet implement MSG_WAITALL, urgent data or socket timeouts.
Peer credentials are the kernel's creation-time PID/effective UID/GID snapshot;
fork/UID changes do not rewrite that identity. SHUT_WR preserves incoming replies
while allowing the peer to drain queued bytes and observe EOF. Shutdown affects
all duplicates of the endpoint and requires TU_RIGHT_SOCKET_CONTROL, as do the
implemented socket options. Connected datagrams, ancillary records and native scoped connection setup are
described below.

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

On the Ryzen 9950X, with vCPUs on same-LLC CPUs 1 and 2, the full-LTO BIOS
guest measured 1.93 µs per 64-byte socketpair transfer and 1.99 µs through
an established pathname stream. At 4 KiB the same copy loop sustained
1,824 MiB/s through socketpair and 1,770 MiB/s through the pathname stream.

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
before a second list and returns the first list along with its byte. The kernel
allocates each list to the submitted count under the socket byte budget.
Large send-control snapshots also follow `net.core.optmem_max`, which defaults
to 128 KiB. Queued descriptors hold admitted descriptor-owner
leases, file pins and a snapshot of the sender's per-FD rights. These owners keep
last-close endpoints alive in transit; ordinary in-flight I/O pins do not. Closing
or attenuating the original FD does not revoke the admitted transfer. Both the channel and source descriptors
require TU_RIGHT_TRANSFER when sending handles; receiving ancillary data also
requires that right on the receiving endpoint. Received FD flags are independent,
with MSG_CMSG_CLOEXEC available; shared open-file flags/offsets remain shared.

Namespace-backed files, [PTY endpoints](pty.md) and reviewed leaf descriptions
(including shared memory and Internet sockets) may be transferred.
Local IPC endpoints, listeners and scope FDs return ENOTSUP, preventing
reference cycles without pretending to provide a general collector. Shared-memory objects
contain no outgoing file references. Closing/shutting down a receiving endpoint
drops queued references outside transport locks. Plain read/recv consumes and
closes unrequested ancillary references; MSG_PEEK duplicates accepted references
and retains the queued originals.

Receive reserves FD slots, performs payload/control/header copies, then publishes
the received slots. Failed copies remove reservations and preserve the queued
record. Insufficient control space or a full descriptor table delivers available
handles with MSG_CTRUNC and drops the remainder on consumption. No table or queue
spinlock spans copyout, allocation or final file release. Unsupported
control messages/flags are rejected; credentials cannot be forged through a
user-supplied ancillary structure.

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
Ext2 creates an ordinary socket inode subject to the caller's mount namespace,
umask and default ACL.
Destination lookup checks directory search and write access to the inode.
Capability mode blocks pathname lookup. Previously connected descriptors still
work according to their FD rights.

The socket retains its exact bound inode. Rename and unlink change what future
lookups resolve, and existing connections retain their original endpoint.
Closing the bound socket clears the live association. The inode remains visible
until unlinked, and attempts to connect to a stale socket inode return
`ECONNREFUSED`. Ordinary `open` on a socket inode returns `ENXIO`.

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

Ordinary socket sends give the kernel ownership of the accepted bytes. Callers
can immediately overwrite or unmap their source buffer. Connected reads copy
reserved queue spans directly into the receiver's buffer. A future zero-copy
ownership-transfer protocol must explicitly define when writable aliases are
revoked and when the sender may reuse the backing.

`make test-unix-sockets` and `make test-unix-sockets-uefi` cover inode modes,
permissions, failed-copyout retry, backpressure, credentials, half-close,
shared-memory descriptor handoff, and rename/unlink/rebind on disposable ext2
roots.

Native discovery APIs are `tunix_service_scope`, `tunix_service_listen`,
`tunix_service_connect` and `tunix_service_accept`. A scope is an anonymous
capability namespace inherited through ordinary FD inheritance, with opaque
single-component names of 1 to 255 bytes (no slash), independent of filesystem paths. Publishing requires
WRITE on the scope FD, connecting requires LOOKUP, and accepting requires READ
on the listener FD. Capability mode permits these explicit-handle operations.
The capability namespace remains independent of the pathname socket layer.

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
connects and accepts park on an interruptible event queue. An accept's flags
control the new endpoint; the listener's O_NONBLOCK controls waiting for accept.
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

Descriptor MAP_READ/MAP_WRITE rights constrain a mapping's lifetime maximum;
write requires read on x86. `mprotect` cannot exceed that maximum or grant execute.
WRITE sealing is refused while any write-capable mapping backing remains, including
forked/split/read-protected descendants. SEAL sealing prevents additional seals.
A read-only map created after WRITE sealing cannot later gain write permission.
Shared memory may be passed with SCM_RIGHTS and attenuated mapping rights.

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
See [userspace threading](userspace.md#thread-runtime).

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
section. Historical copy comparisons are consolidated in the history file.

## SysV semaphore sets and typed messages

The compatibility slice adds `semget`/`semop`/`semctl` and
`msgget`/`msgsnd`/`msgrcv`/`msgctl` with native public layouts in `<sys/sem.h>`
and `<sys/msg.h>`. These are separate namespaces and semantic implementations.
Both use generation-safe positive IDs, owner/creator credentials and mode
checks. Objects persist until IPC_RMID. Capability mode denies these ambient-ID
APIs. No ID is reused on counter wrap. See the
[System V admission controls](userspace.md#posix-and-system-v-ipc-sizing) for sizing and
tunable defaults.

Operations evaluate in array order against private candidate values and commit
atomically, including duplicate references to one semaphore. Blocking arrays make
no partial changes; NOWAIT returns EAGAIN. Read permission is required for zero
waits and alter permission for changes, including both for mixed arrays. GETALL,
SETALL, GETVAL, SETVAL, GETPID, GETNCNT, GETZCNT and IPC_STAT/SET/RMID are supported.
Undo rows are allocated on demand outside set locks, charged to metadata budgets,
and indexed by immutable process incarnation. Each row owns a process reference;
numeric PID reuse cannot inherit adjustments. SETVAL/SETALL clear affected undo
adjustments. SEM_UNDO belongs to the process,
is not copied at fork, survives exec and is applied at last-thread retirement
before publishing exit status. Impossible exit adjustments clamp to 0..32767.
Removal wakes blocked operations with EIDRM; ordinary interruption returns EINTR.
There is no FIFO fairness guarantee or timed semop extension yet.

Typed message queues allocate storage per message. The configured byte limit
also bounds the number of records, including empty messages. Type zero receives the oldest message, positive type the
oldest exact match, and negative type the oldest message of the lowest type at or
below its magnitude. Short receive buffers return E2BIG without consumption;
MSG_NOERROR explicitly permits truncation. A reserved receive slot remains stable
across checked copyout, and EFAULT does not consume it. Queue removal wakes blocked
operations with EIDRM. Type and payload are copied before enqueue; no user pointer
is retained. An active operation retains any withdrawn queue or message it
still needs.

IPC_STAT time fields remain zero; RTC-backed CLOCK_REALTIME is not integrated here;
boot-relative seconds are not substituted for epoch timestamps. These APIs do not
claim complete XSI conformance. Named POSIX objects and SysV shared attachments
have their own limits below.


## POSIX named IPC and SysV shared attachments

`mq_open/close/unlink/send/receive/getattr/setattr` provide bounded named priority
queues: highest priority first, FIFO within a priority, including zero-byte messages.
Names are `/name` with no further slash and a component of up to 255 bytes. Objects retain creator
UID/GID and umask-filtered mode; lookup checks access, and unlink is restricted to
owner/root. Descriptors are CLOEXEC, preserve admitted authority across UID
changes, share O_NONBLOCK through dup/fork and support poll/select. Unlink removes
only the name; open descriptions and blocked operations retain the queue. Names
can be reused without retargeting old descriptors. Priorities range from 0
through 32767. See the [queue defaults and limits](userspace.md#posix-and-system-v-ipc-sizing).
Receive requires a buffer at least mq_msgsize; failed payload/priority copyout does
not consume the reserved record. Timed calls use absolute CLOCK_REALTIME
deadlines by default. `mq_clocksend/receive` also accept CLOCK_MONOTONIC.
`mq_notify` allows one process-owned registration per queue. `SIGEV_SIGNAL`
reserves signal storage at registration and sends `SI_MESGQ` with the supplied
payload on the next empty-to-nonempty transition. A blocked receiver takes
precedence and leaves the subscription armed. The transition consumes a
`SIGEV_NONE` registration without sending a signal. Explicit removal, close
and owner exec/exit retire registrations. `SIGEV_THREAD` uses the same
process-local callback delivery as [timers](userspace.md#process-interval-timers).

`shm_open/unlink`, `ftruncate`, `sem_open/close/unlink` and process-wide inherited
`umask` are implemented. Shared-memory objects begin at zero length, have stable
backing identities and default CLOEXEC descriptors, and support read-only or
read/write opens. Permissions constrain a mapping's lifetime maximum. Names and
open references are independent; unlink followed by recreation produces a new
object. Named semaphore publication includes initialized shared storage, and libc
caches mappings by object identity, so repeated opens return the same pointer
until matching closes. Its cache lock participates in the libc fork transaction;
the child inherits mappings/refcounts and resets the copied private lock. These
namespaces are denied in capability mode; existing mappings/descriptors remain
usable. Shared-memory and semaphore names occupy separate domains in a
demand-allocated registry. Pageable backing allocates sparse page slots on
fault. Creation uses a sleeping namespace transaction, and fast mapped
operations never acquire that namespace lock.

Live named-object resizing is implemented: ftruncate and O_TRUNC invalidate
mapped aliases with completed TLB shootdowns, preserve VA reservations and zero
newly exposed bytes on regrowth. Named objects may map beyond current EOF; whole
pages beyond EOF generate SIGBUS/BUS_ADRERR. Truncated futex/event words wake
with EFAULT and cannot reconnect after regrowth. Fixed native objects and SysV
segments retain their existing contracts. See [shared-memory resize](shared-memory.md)
for partial-page semantics, admission barriers, error precedence and qualification.
Shared-object retirement remains independent of name and descriptor life.

`shmget/shmat/shmdt/shmctl` implement SysV shared segments using the same backing
objects. Attachments belong to address spaces, retain segment metadata, are copied
at fork, and retire on detach, exec or last space release. IPC_RMID removes the key
immediately and marks attached objects for deletion; IPC_STAT can inspect the
marked ID until the last attachment retires. New attachment to marked IDs returns
EIDRM. A concurrent attachment admitted before removal may finish. Key reuse gets
a new monotonic ID and cannot redirect old mappings. Read-only attachments cannot
gain write access through mprotect; SHM_RND rounds to 4096 and explicit addresses
never replace existing regions. Attachment records allocate on demand.
Whole-range munmap detaches, but partial removal of a SysV attachment returns
EINVAL to avoid later detaching unrelated mappings from a reused hole. Shared
CLONE_VM spaces share the attachment table; ordinary fork duplicates it.
SHM_REMAP/EXEC/LOCK and huge-page flags are not implemented. IPC_STAT timestamps
remain zero; shm_lpid currently records the last explicit successful attachment,
not exit/exec detach identities. `ftok` supplies the conventional truncated
project/device/inode key and does not promise collision freedom.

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

Past copy/ring measurements are in [historical notes](historical_notes.md#ipc-measurements).
Current AUTO policy is defined by [synchronization](synchronization.md), including
the WAITPKG mutex/RW exception. Unavailable backends do not count as execution.

F_SETFL and mq_setattr serialize open-description flag updates with old-attribute
copyout, without holding table spinlocks across copies. Named shared memory checks
both descriptor rights and open access mode before sealing; a read-only opener
cannot deny a writer's future write mappings.
