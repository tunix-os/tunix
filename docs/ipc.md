# IPC architecture and implementation plan

Tunix will provide a capability-controlled native IPC core with POSIX, BSD and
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
| Readiness | Multiplexing | Common subscriptions for poll/select and later kqueue/epoll |
| POSIX and SysV IPC | Portability | Separate semantic layers over common primitives |

Start with anonymous channels/socketpair, then controlled discovery. Named local
sockets and FIFOs need mutable in-memory nodes with owning references, not a disk
filesystem. Network protocols and persistent filesystems remain separate work.
The first service demonstration uses an embedded userspace program and synthetic
requests. VFS operations must release ordinary VFS/VM locks before service waits;
service bootstrap must not recursively depend on the service itself.

## Authority and lifecycle

Add process credentials (UID/GID, supplementary groups and authenticated peer
identity), object ownership and per-descriptor rights. Rights live on descriptor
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

Process-shared futexes need backing-object-plus-offset keys and owning references
across unmap/remap/fork, rather than the current address-space-plus-VA identity.
Begin with single-producer/single-consumer rings per direction and multiple queues
for concurrency. Validate indices, lengths and ownership transitions. Shared data
remains mutable by the peer; copy security-sensitive metadata into private memory
before using it. Receiver read-only permissions do not make data immutable while
another writable alias exists. Sealing must account for all such mappings.

## Performance and x86 policy

Reduce crossings, copies, cache contention and wakeups first. Separate hot queue
indices by cache line, publish with acquire/release ordering, and batch operations.
Reuse qualified bounded MWAITX waits followed by kernel parking; qualify and
measure WAITPKG on Alder Lake before selecting it automatically. Hardware waits
do not replace the lost-wakeup protocol. Evaluate scalar and capability-gated
ERMS/FSRM copies by size. SIMD copies require measured benefit including state
cost, preserving production GPR-only rules. Do not depend on TSX or AVX-512, flush
coherent RAM unnecessarily, weaken KPTI/CET, or assume active PCID coverage.

## Implementation stages

1. **Authority and lifecycle:** credentials, per-FD rights, bounded descriptor
   growth, object references, quotas and transfer rules; document fork/exec/close.
2. **Channels and readiness:** copied channel pairs, pipes, blocking/nonblocking
   operations, peer closure, cancellation and readiness subscriptions; poll/select
   first with lifetimes suitable for later kqueue/epoll.
3. **Sockets and services:** UNIX sockets, authenticated peers, descriptor passing,
   controlled discovery and a concurrent userspace service with crash recovery.
4. **Shared fast paths:** backing objects, permissions/seals, shared futexes,
   process-shared synchronization and measured rings with wait/park alternatives.
5. **Compatibility:** POSIX named shared memory/semaphores/message queues; SysV
   shared memory, typed messages and semaphore sets including atomic multi-op and
   undo semantics. Preserve each API's ordering, lifetime and permissions.
6. **Hardening and qualification:** malformed input, exhaustion, reference cycles,
   close/unmap races, service death, fairness and sustained load at 1/4/16 CPUs.

Each stage adds relevant tests and benchmarks from its first working transport:
ping-pong, one-way bandwidth, small-message fan-in, bulk transfer, handle passing,
idle-to-active latency and slow/malicious receivers. Record p50/p95/p99, CPU time,
copies, syscalls, wakes/IPIs, memory and backpressure. Preserve raw samples under
BUILD_DIR; separate scheduler effects and VM measurements from hardware claims.

## Current implementation scope

The implemented bounded subset now covers FD authority and credentials, channels,
pipes/readiness, UNIX stream/packet/datagram pairs, restricted descriptor passing,
scoped native discovery and service recovery, shared backing/seals/futexes,
process-shared synchronization, SPSC rings, POSIX named shared memory/semaphores/
priority queues, and SysV shared attachments/typed messages/atomic semaphore sets
with SEM_UNDO. Later sections define each acceptance point, quota and limit.

This is not full POSIX/XSI or Linux binary compatibility. Pathname-bound sockets
and FIFOs still require mutable owning VFS nodes; native scoped discovery does not
pretend to provide those pathname APIs. Live mapped-object truncation, mq_notify,
realtime clocks/timestamps and general endpoint transfer remain follow-up work.
Capability mode is explicit, inherited descriptors retain authority, and closing
one handle does not revoke independently held references or mappings.

## Continuation review: live truncation requires a VM ownership change

The dedicated [VM resize and invalidation plan](vm-shared-resize-plan.md) expands
this review into ownership, transaction, futex/fault and validation work. The
independent [scheduler proposal](scheduler-plan.md) does not remove this VM
correctness dependency.

The continuation review stopped at this architectural boundary, per the user's
instruction to stop on a major issue. No runtime behavior was changed by this
review. The existing EBUSY restriction is intentional and remains necessary.

`SharedObject` in `kernel/mm/user_memory.cpp` counts mapping leases but has no
reverse index identifying the address spaces and virtual ranges holding them.
Backing references survive splits and fork, so a backing count is not a list of
PTEs to invalidate. `populate_locked` accesses the frame array under an object
page-domain lock; `resize_shared` replaces that array under the seal lock only
after proving that no mapping or futex pin exists. Removing the exclusion would
introduce unsynchronized frame-array access as well as leave resident mappings
usable beyond the new end. Shared futex keys also retain direct word aliases
through object ownership, rather than independent frame references.

The proposed implementation is a coordinated VM change:

1. Add a bounded, lifetime-safe mapping index from shared objects to address
   spaces/ranges. Update it transactionally through map, split, fork, unmap and
   final space release. Avoid an owning Space -> object -> Space reference cycle;
   lookup must acquire temporary space pins safely against retirement.
2. Serialize extent changes per object and establish a lock order compatible
   with the existing space-topology -> page-domain path. Snapshot mapping pins
   without retaining the index lock while acquiring topology locks. A generation
   or invalidation-in-progress protocol must prevent concurrent faults, fork and
   new mappings from escaping the invalidation pass. Do not wait for a resize
   while holding a topology lock that the resizer needs.
3. Invalidate removed pages in every affected root, acknowledge targeted TLB
   shootdowns, and only then retire frames. Preserve reservations for later
   regrowth, exclude checked-copy aliases during invalidation, and define
   partial-page clearing alongside concurrent user writes.
4. Give shared futex pins independent frame lifetime and specify waiter behavior
   across shrink/regrowth without turning a stale alias into freed memory. Keep
   queue predicates nonfaulting and preserve the bucket/wait/thread lock order.
5. Return a typed fault result so accesses to removed backing pages can deliver
   SIGBUS while protection/unmapped-address faults retain SIGSEGV. Today
   `resolve_fault` returns only bool and failed page faults select SIGSEGV.

A bounded scan of all live address spaces is an alternative to reverse mappings,
but would still need safe space registration/retirement, race exclusion and the
futex/fault changes. Prefer the object index for work proportional to the object's
mappings and to avoid coupling truncation cost to unrelated processes. This is a
proposal, not an implemented or validated lock protocol.

Acceptance tests must include shrink/regrow with aliases in forked processes,
resident and absent pages, partial-page zeroing, concurrent fault/copy/map/fork/
unmap/exit, sleeping shared futexes, quota rollback and allocation failure. Run
these at 1/4/16 CPUs with production boot, GPR auditing and the existing VM and IPC
regressions. Scheduler policy and hardware wait selection need no change.

Other pending work remains independent: mutable owning VFS nodes for pathname
sockets/FIFOs; one-shot mq_notify registration/delivery/close/exit semantics; and
a real wall-clock source plus clock-change-aware realtime deadlines. None was
implemented by this review, and none should be claimed complete on the strength
of the existing bounded-subset tests.

## References

- [Capsicum](https://man.freebsd.org/cgi/man.cgi?manpath=FreeBSD+13.3-RELEASE&query=capsicum&sektion=4)
- [UNIX-domain sockets and descriptor passing](https://man7.org/linux/man-pages/man7/unix.7.html)
- [FreeBSD kqueue](https://man.freebsd.org/cgi/man.cgi?query=kqueue&sektion=2)
- [POSIX shared memory](https://pubs.opengroup.org/onlinepubs/009695099/functions/shm_open.html)
- [POSIX semaphore sets](https://pubs.opengroup.org/onlinepubs/9799919799/functions/semget.html)

## First slice validation and continuation

On 2026-10-15, native KVM userspace regressions passed at 1/4/16 CPUs with
MWAITX enabled. New coverage checks monotonic rights reduction, forbidden
operations, independent duplicates/fork tables, shared thread tables, exec
inheritance, high CLOEXEC slots, concurrent table growth and fork snapshots.
The existing VFS exhaustion test now fills all 256 slots and checks recovery.
Host sanitizer tests and C/C++ header checks, production GPR auditing,
SELF_TESTS=0/SCHED_DEBUG=0/LOG_LEVEL=0 ring-3 boot and the PS/2 keyboard/VFS suite
passed. Logs are under `build/ipc-authority-*.log`; raw generated artifacts remain
outside Git. No IPC transport performance claim is made by this foundation.

The following slices implement the stage-1 credential/confinement checks and
stage-2 copied transports/readiness. Stage 3 begins with UNIX stream and sequenced-packet socket pairs.
Continue with socket message semantics, descriptor transfer, controlled discovery
and service recovery before claiming stage 3 complete. Shared backing/futexes,
POSIX/SysV compatibility and the full qualification matrix remain later stages.

## Credentials and capability mode

Credentials are process-wide (all pthreads share them), copied under a short
lock at fork, and retained across exec. Real/effective/saved UID/GID, setuid/setgid,
seteuid/setegid, setres/getres IDs and up to 16 supplementary groups are supported.
UID 0 may set identities/groups; unprivileged changes obey saved-ID rules. Exec
resets saved IDs to effective IDs; set-ID executables, account databases, sessions
and user namespaces are not implemented. Permission checks use value snapshots;
no credential lock spans user copies, allocation or blocking. The existing native
siginfo structure still has no si_uid member; peer credentials for IPC remain to
be defined with the transport ABI.

VFS checks search permission while walking directories, read/write access on
open, and execute permission for executable images and their interpreter. Node
ownership is explicitly stored (currently root-owned immutable nodes). Console
and tty nodes are 0600; null/zero remain 0666. Existing descriptors keep their
open authority after a UID change. Signal sends check caller real/effective UID
against target real/saved UID, or effective root; group sends require at least one
permitted target. Sessions and the same-session SIGCONT exception are deferred.

`tunix_cap_enter()` is irreversible and inherited. Global path APIs, ambient cwd,
path-based exec, foreign PID signals/group lookups and group mutation are denied.
Explicit-directory openat/fstatat can traverse descendants but reject absolute
paths and every `..` component. Symlinks do not exist; adding them requires a
beneath-directory resolver before enabling them here. Native fexecve is pending,
so services enter capability mode after exec/startup. Existing descriptors and
explicit device grants remain usable. `tunix_device_rights_limit()` only reduces
the inherited device mask; UID changes do not implicitly revoke granted devices.
Dropping that mask blocks later I/O/bind/wait/ack admission, but unbind may release
an owned binding. Already-admitted operations may finish, as with FD attenuation.
This is authority confinement, not protection against resource exhaustion or
against peers with whom the process deliberately shares writable memory.

## Copied transports and readiness

`pipe`/`pipe2`, native `tunix_channel_pair`, `poll` and `select` are implemented.
Pipes are byte streams with 4096-byte atomic writes; larger writes may interleave
and nonblocking writes may return partial progress. Native channels preserve
1..4096-byte records; too-small reads return EMSGSIZE without consuming a record.
Each direction holds 16384 bytes and channels hold at most 64 records. Zero-byte
native channel read/write is a no-op. Empty/full nonblocking operations return
EAGAIN; drained peer closure yields EOF, and writes to a closed reader generate
SIGPIPE/EPIPE. Failed read copyout leaves queued data intact.

A transport consumes one of 64 system object slots and one of 16 slots charged
to its creator's real UID. Charges survive fork and credential changes and retire
only with the last endpoint reference. Queues are allocated up front; no allocation
occurs under queue locks. A pipe currently allocates the same two-queue object as
a bidirectional channel. Descriptor exhaustion is EMFILE; transport quota
exhaustion is ENFILE. Pair creation reserves two unpublished slots, copies the
result, then publishes both; failed creation drops all references and charges.
Concurrent fork excludes unpublished reservations and targeted dup2 returns EBUSY.

Readiness is a level snapshot. Each admitted poll/select pins its file descriptions
and subscribes to their sources before scanning. Sources coalesce wake events;
clearing before scanning and rechecking while enrolling closes the lost-wakeup
window. Unsubscription precedes pin release. Concurrent descriptor close/reuse
does not retarget or revoke an admitted poll; applications must coordinate those
operations. Every watched FD requires TU_RIGHT_POLL. Terminal readiness uses real
input publication, not a permanently readable fallback. Invalid nonnegative FDs
produce POLLNVAL in poll and EBADF in select; negative poll FDs are ignored.

`select` supports up to FD_SETSIZE=256 with microsecond relative timeouts. It
leaves timeval unchanged, counts ready bits across sets, and reports EOF as read
readiness. POLLPRI is defined, but no current backend produces exceptional data.
Atomic signal-mask replacement (pselect/ppoll), kqueue and epoll are pending.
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
described below; pathname-bound sockets remain pending.

## Copy tuning and benchmark reproduction

`make benchmark-ipc USER_TEST_CPUS=4` runs thread/process round trips through pipes
and channels at 16/64/256/4096 bytes, retaining nine warmed samples per workload,
p50/p95/p99/max and metadata under BUILD_DIR. These are virtualized round-trip
wall times, including clock-read syscall and scheduler costs; they are neither
one-way latency nor host CPU residency measurements. Fan-in, throughput, service
recovery and shared-memory comparisons still need their own workloads.

Checked user-memory copies and ring spans use a GPR-only RAM-copy helper. It uses
REP MOVSB for FSRM, or for ERMS at 256 bytes and above; otherwise REP MOVSQ plus a
byte tail. Both forms are baseline-safe, so migration after the tuning snapshot
cannot cause an unsupported instruction. This helper accepts only nonoverlapping
validated kernel RAM, never raw user addresses or MMIO. Ring wrapping uses at
most two spans. Host tests exercise every size through a page, alignments and
protected boundaries for all tuning selections; production instruction auditing
continues to reject SIMD.

Initial four-CPU measurements reduced 4096-byte median round trips from about
25.6–25.9 microseconds to 17.3–17.7 microseconds for the combined checked-copy and
ring-copy change. Small-message results are near 15–16 microseconds and noisier.
Raw baseline and first candidate data are in `build/ipc-baseline-4` and
`build/ipc-copy-4`; these are development VM measurements, not universal hardware
claims. Scheduler policy, CET, KPTI and checked-copy boundaries are unchanged.

The isolated later run in `build/ipc-current-4` measured 16.4–17.0 microseconds
for 4096-byte round trips with the added readiness/socket code. The earlier repeat
in `build/ipc-copy-repeat-4` overlapped another regression VM and is excluded from
performance comparisons. Metadata now includes CPU information and hashes of
tracked and untracked source files as well as the built image. ERMS/FSRM tuning
on other hardware, notably Intel, still needs native measurements.

## Validation of credentials, copied IPC and socket pairs

On 2026-10-15, the following checks passed on the development KVM host:

- `make test` (including credentials policy and guard-page RAM-copy tests).
- `make test-userspace USER_TEST_CPU_PM=1 USER_TEST_CPUS=1`, and the 4/16 CPU
  variants: credentials/confinement, copied IPC, readiness, stream/packet pairs,
  signals, peer death and quota recovery alongside the existing runtime suite.
- The final four-CPU run additionally filled the descriptor table, left one slot
  free and verified atomic failure of pair creation without output publication.
- Production GPR auditing and SELF_TESTS=0/SCHED_DEBUG=0/LOG_LEVEL=0 ring-3 boot.
- `make test-keyboard`, including actual PS/2 injection and VGA checks.
- `make test-platform test-baseline test-faults test-interrupts test-xstate`:
  27 expected boot/panic results, including actual XSAVEC execution with mask
  0x207, plus forced XSAVE and FXSAVE. This does not establish active PCID or
  AVX-512 coverage.
- C11/C++20 public-header syntax/layout checks and `git diff --check`.

Logs are `build/ipc-final-{1,4,16}.log`, `build/ipc-final-host.log`,
`build/ipc-production.log`, `build/ipc-keyboard.log` and
`build/ipc-kernel-regressions.log`. The first foundation was committed as
`3a677cd`; that slice was subsequently committed as `b64e470`. The continuation below adds
descriptor passing, datagrams, services and the shared/compatibility work. Earlier
logs qualify their historical slice; later logs cover the expanded subset.

## Descriptor transfer and native scoped services

The copied-IPC foundation is committed as `b64e470`. The next slice adds
`sendmsg`/`recvmsg` with up to 16 iovecs and four SCM_RIGHTS descriptors per
record on UNIX sequenced-packet and connected datagram pairs. Stream message
calls accept scatter/gather data but reject ancillary sending until byte-position
association is implemented. Queued descriptors hold owning file references and
a snapshot of the sender's per-FD rights. Closing or attenuating the original FD
does not revoke the admitted transfer. Both the channel and source descriptors
require TU_RIGHT_TRANSFER when sending handles; receiving ancillary data also
requires that right on the receiving endpoint. Received FD flags are independent,
with MSG_CMSG_CLOEXEC available; shared open-file flags/offsets remain shared.

Immutable namespace-backed file descriptions and shared-memory leaf objects may
currently be transferred.
Anonymous IPC endpoints, listeners and scope FDs return ENOTSUP, preventing
reference cycles without pretending to provide a general collector. Shared-memory objects contain no outgoing file references. Closing/shutting down a receiving endpoint
drops queued references outside transport locks. Plain read/recv consumes and
closes unrequested ancillary references; MSG_PEEK duplicates accepted references
and retains the queued originals.

Receive reserves FD slots, performs payload/control/header copies, then publishes
the received slots. Failed copies remove reservations and preserve the queued
record. Insufficient control space or a full descriptor table delivers available
handles with MSG_CTRUNC and drops the remainder on consumption. No table or queue
spinlock spans copyout, allocation or final file release. At most 64 records and
four handles per record bound each direction's queued references. Unsupported
control messages/flags are rejected; credentials cannot be forged through a
user-supplied ancillary structure.

Connected SOCK_DGRAM pairs preserve records and empty messages, support descriptor
passing, and do not interpret peer closure as stream EOF. With no queued data,
nonblocking receive remains EAGAIN; sending to the lost peer returns ECONNREFUSED
without SIGPIPE. Datagram named addressing and sendto/recvfrom address handling
remain separate work.

Native discovery APIs are `tunix_service_scope`, `tunix_service_listen`,
`tunix_service_connect` and `tunix_service_accept`. A scope is an anonymous
capability namespace inherited through ordinary FD inheritance, with opaque
1..63-byte names (no slash), independent of filesystem paths. Publishing requires
WRITE on the scope FD, connecting requires LOOKUP, and accepting requires READ
on the listener FD. Capability mode permits these explicit-handle operations.
This is not pathname-bound BSD socket compatibility; mutable VFS paths and
socket/bind/listen/connect/accept pathname APIs still need their own integration.

Scopes hold weak listener-name references under their lock. Listeners retain
their scope; lookup pins a separate listener reference before unlocking. Closing
the final listener file removes its name, marks it closed, wakes pending connects
and releases pending server endpoints. Names may then be reused without retargeting
old connections. Pending connections own endpoint references, and accept reserves
the head across FD installation. Listener polling reports queued connections.
Listener and connector creation-time identities authenticate opposite ends of an
accepted connection. No scope/queue/table lock spans allocation or final release.

Limits are 16 scopes system-wide/four per real UID, 64 listeners system-wide/16
per real UID, 16 names per scope and 1..16 pending connections per listener.
Connection transports are additionally charged to their creator through existing
transport quotas. Backlog-full nonblocking connects return EAGAIN; blocking
connects and accepts park on an interruptible event queue. An accept's flags
control the new endpoint; the listener's O_NONBLOCK controls waiting for accept.
Scope/listener descriptors remain nontransferable through SCM_RIGHTS for now.

The embedded init regression forks a confined four-worker synthetic service,
exercises concurrent versioned requests with generation/request IDs, authenticates
peers, kills the service with an accepted request incomplete, checks old-connection
closure/name removal, then starts and contacts a new generation. This demonstrates
transport recovery, not exactly-once execution or automatic replay of uncertain
requests. A one-CPU regression exposed delayed file-table release behind internal
Process snapshot references. Last-thread retirement now releases the process's
file-table reference before publishing waitable exit status, so zombies do not
retain service names or queued IPC resources merely through internal metadata pins.


## Shared backing, futex identity and synchronization

`tunix_shm_create` creates fixed-size page-aligned nonexecutable shared objects;
`mmap(MAP_SHARED)` maps them at independent addresses. Frames populate on demand,
are owned by the object, and are retained independently by page tables. Fork keeps
shared mappings shared; private mappings retain COW behavior. File close does not
remove mappings. Limits are 16 MiB/object, 64 objects/64 MiB system-wide, and 16
objects/16 MiB per creator real UID, charged for reserved size before publication.
This is a native API, not yet `shm_open` or resizable POSIX shared memory.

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
No shared object embeds process-local pointers. Robust owner-death recovery,
priority inheritance and cancellation remain unsupported.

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
these counters are not whole-system syscall counts or host CPU residency. Initial
byte-copy results are retained under `build/ipc-ring-bytecopy-4`; compare the later
REP-copy run before making performance claims. Batching/one-way throughput and
broader hardening remain necessary before stage 6 is complete.

The descriptor/scoped-service tests passed at 1/4/16 CPUs. Shared-memory and
process-shared synchronization tests passed at 1/4/16 CPUs; initial ring correctness
passed at four CPUs. Logs are `build/ipc-services-fixed-{1,16}.log`,
`build/ipc-services-4.log`, `build/ipc-pshared-{1,4,16}.log` and
`build/ipc-ring-4.log`. These results establish the documented subset, not full
POSIX compatibility or completion of the remaining compatibility stage.

## SysV semaphore sets and typed messages

The compatibility slice adds `semget`/`semop`/`semctl` and
`msgget`/`msgsnd`/`msgrcv`/`msgctl` with native public layouts in `<sys/sem.h>`
and `<sys/msg.h>`. These are separate namespaces and semantic implementations.
Each has 64 system objects/16 per creator real UID, generation-safe positive IDs,
owner/creator credentials and mode checks. Objects persist until IPC_RMID;
capability mode denies these ambient-ID APIs. No ID is reused on counter wrap.
Creation and all user copies allocate/block outside object spinlocks.

Semaphore sets have up to 32 values (0..32767), with up to 64 operations per call.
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

Typed message queues hold up to 64 records with 4096-byte payloads. The default
byte limit is 16384; IPC_SET permits the owner to reduce it and root to raise it
up to 65536. Empty records consume a record slot and are additionally bounded by
the byte-limit value. Type zero receives the oldest message, positive type the
oldest exact match, and negative type the oldest message of the lowest type at or
below its magnitude. Short receive buffers return E2BIG without consumption;
MSG_NOERROR explicitly permits truncation. A reserved receive slot remains stable
across checked copyout, and EFAULT does not consume it. Queue removal wakes blocked
operations with EIDRM. Type and payload are copied before enqueue; no user pointer
is retained. Storage is preallocated per queue and charged until the final active
operation releases the removed object.

IPC_STAT time fields currently remain zero because CLOCK_REALTIME does not exist;
boot-relative seconds are not substituted for epoch timestamps. These APIs do not
claim complete XSI conformance. The following slice adds named POSIX objects and SysV shared attachments with
explicit limitations described below. The four-CPU userspace
suite passed both new SysV suites (`build/ipc-semaphore-final-4.log` and
`build/ipc-sysvmsg-4.log`); the initial semaphore suite also passed at one and
sixteen CPUs (`build/ipc-shared-sysvsem-{1,16}.log`).


## POSIX named IPC and SysV shared attachments

`mq_open/close/unlink/send/receive/getattr/setattr` provide bounded named priority
queues: highest priority first, FIFO within a priority, including zero-byte messages.
Names are `/name` with no further slash, at most 63 bytes. Objects retain creator
UID/GID and umask-filtered mode; lookup checks access, and unlink is restricted to
owner/root. Descriptors default CLOEXEC, preserve admitted authority across UID
changes, share O_NONBLOCK through dup/fork and support poll/select. Unlink removes
only the name; open descriptions and blocked operations retain the queue. Names
can be reused without retargeting old descriptors. Limits are 64 queues globally,
16 per real UID, 1..64 messages, 1..4096 bytes/message and priorities 0..32767.
Receive requires a buffer at least mq_msgsize; failed payload/priority copyout does
not consume the reserved record. Standard realtime timed calls return ENOTSUP;
`mq_clocksend/receive` support explicit CLOCK_MONOTONIC absolute deadlines.
Asynchronous mq_notify notification is not implemented.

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
usable. Shared-memory and semaphore names occupy separate domains in a bounded
64-name table and share the existing backing-object quotas, including zero-length
objects. Creation uses a sleeping namespace transaction; fast mapped operations
never acquire that namespace lock.

The first ftruncate subset requires every mapping and retained shared futex key
to retire before a size change (EBUSY otherwise). It supports non-page-aligned
sizes up to 16 MiB, preserves retained content, zeroes discarded partial-page tails,
and updates reserved-size quotas. Native `tunix_shm_create` objects remain fixed
size. Mapping beyond the rounded object extent is rejected rather than creating
future SIGBUS pages. Resizing live mapped objects and precise beyond-EOF fault
semantics remain VM follow-up work; this is not full POSIX shared-memory conformance.
The namespace transaction does not hold a spinlock across allocation, copyout or
blocking. Shared-object retirement remains independent of name and descriptor life.

`shmget/shmat/shmdt/shmctl` implement SysV shared segments using the same backing
objects. Attachments belong to address spaces, retain segment metadata, are copied
at fork, and retire on detach, exec or last space release. IPC_RMID removes the key
immediately and marks attached objects for deletion; IPC_STAT can inspect the
marked ID until the last attachment retires. New attachment to marked IDs returns
EIDRM. A concurrent attachment admitted before removal may finish. Key reuse gets
a new monotonic ID and cannot redirect old mappings. Read-only attachments cannot
gain write access through mprotect; SHM_RND rounds to 4096 and explicit addresses
never replace existing regions. There are 32 attachment slots per address space.
Whole-range munmap detaches, but partial removal of a SysV attachment returns
EINVAL to avoid later detaching unrelated mappings from a reused hole. Shared
CLONE_VM spaces share the attachment table; ordinary fork duplicates it.
SHM_REMAP/EXEC/LOCK and huge-page flags are not implemented. IPC_STAT timestamps
remain zero; shm_lpid currently records the last explicit successful attachment,
not exit/exec detach identities. `ftok` supplies the conventional truncated
project/device/inode key and does not promise collision freedom.

The complete implemented IPC subset passed the expanded userspace suite at one
and sixteen CPUs (`build/ipc-compat-{1,16}.log`), with four-CPU slice logs
`build/ipc-mqueue-4.log`, `build/ipc-named-4.log` and
`build/ipc-sysvshm-fixed-4.log`. The first SysV attachment run correctly rejected
partial unmapping but exposed an incorrect ENOMEM translation; `unmap_checked`
now preserves EINVAL for that contract and the rerun passed. All new suite markers
are explicit requirements of `make test-userspace`.

## Final qualification of the delivered subset

The continuation implements the bounded core of stages 3–5 and adds stage-6
qualification alongside the previously committed authority/copied-transport work.
The compatibility omissions above remain explicit follow-up work, especially
pathname-bound sockets/FIFOs, live truncation, mq_notify and realtime timestamps;
these tests must not be described as full POSIX/XSI conformance.

Final functional validation on the development KVM host:

- Expanded userspace regression at 1/4/16 CPUs with native MWAITX opt-in:
  `build/ipc-hardened-{1,4,16}.log`. The suite includes descriptor-copy rollback,
  quota recovery, service crash/restart, shared futex unmap/remap, seals, cross-VA
  shared synchronization, malformed rings, SysV atomic operations/undo, typed
  messages, priority queues, named objects and attachment retirement.
- Mapping/resize races and named-semaphore cache mutation during fork, including
  child cache-lock repair: `build/ipc-races-fixed-4.log` and the hardened matrix.
  Read-only shared descriptors cannot add write seals; the final four-CPU run
  explicitly checks this authority boundary.
- Host sanitizer tests and production GPR auditing:
  `build/ipc-qualification-host.log`. Broad platform/baseline/fault/interrupt/xstate
  checks produced 27 expected boot/panic successes in
  `build/ipc-qualification-arch.log`. Optional hardware execution remains limited
  to what the host actually exposes; this does not establish PCID or WAITPKG coverage.
- SELF_TESTS=0/SCHED_DEBUG=0/LOG_LEVEL=0 boot requiring both ring-3 hello and keyboard
  readiness: `build/ipc-qualification-production.log`. PS/2 injection, VGA checks
  and VFS/terminal lifecycle: `build/ipc-qualification-keyboard.log`.
- C11/C++20 public-header layout/syntax checks, clang-format verification and
  `git diff --check` passed. The regular test target explicitly requires every new
  IPC success marker, rather than accepting an otherwise successful boot.

The final benchmark matrix is retained in `build/ipc-qualified-{1,4,16}` with
image/source hashes, QEMU revision, CPU configuration, raw serial samples and JSON.
It contains 41 latency workloads (pipe/channel/ring variants plus SCM_RIGHTS),
six process throughput workloads, and nine four-producer fan-in samples. Fan-in
checks per-producer ordering and payload integrity and reports p50/p95/p99 plus
fastest/slowest producer completion. Handle passing includes receive installation
and closing the received descriptor before acknowledgement. Throughput pumps 1024
messages through bounded queues before acknowledgement, amortizing notifications.
Its scheduled-time and wait/wake counters describe the parent only.

| Guest CPUs | 4 KiB channel round trip | 4 KiB AUTO ring round trip | 4 KiB channel throughput | 4 KiB AUTO ring throughput |
| --- | ---: | ---: | ---: | ---: |
| 1 | 10.9 us | 7.9 us | 567 MiB/s | 639 MiB/s |
| 4 | 17.8 us | 16.5 us | 2238 MiB/s | 22646 MiB/s |
| 16 | 21.1 us | 19.8 us | 1663 MiB/s | 6482 MiB/s |

These are medians of nine warmed virtualized samples, not host CPU residency,
DRAM bandwidth or scheduler-independent transport latency. The reusable working
set is cache-resident; setup/mapping and cleanup costs are separate. Earlier
isolated four-CPU runs varied substantially (`build/ipc-throughput-4` and
`build/ipc-throughput-repeat-4`): channel bulk rates were 1546–2340 MiB/s and AUTO
rings 6383–23920 MiB/s. Keep both rather than selecting the fastest run. The
one-CPU wait policy parks promptly; the SMP AUTO policy uses only qualified,
independently bounded MWAITX attempts before the shared futex slow path. WAITPKG
remains gated and is not automatically selected without relevant hardware data.
Scheduler policy, CET/KPTI, xstate preservation and production GPR rules remain intact.

Two additional audit fixes accompany this slice. F_SETFL and mq_setattr serialize
open-description flag updates with old-attribute copyout, preventing inconsistent
snapshots under concurrent writers without holding table spinlocks across copies.
Named shared memory checks both descriptor rights and open access mode before
sealing, so a read-only opener cannot deny a writer's future write mappings.
