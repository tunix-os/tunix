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

The first stage now implements native per-FD attenuation and descriptor tables
that grow from 32 inline slots to a 256-slot ceiling. See [the VFS contract](vfs.md#descriptor-authority)
for admission, inheritance and limitations.
Process credentials, immutable-node ownership checks, signal permission checks,
irreversible capability mode and monotonic device-authority reduction are now
implemented. Copied channels, pipes, poll/select and UNIX stream/sequenced-packet socket pairs
now share bounded transport storage and event-driven waits. Descriptor passing,
named sockets, shared memory and POSIX/SysV named IPC remain pending.
Descriptor rights alone do not confine a process. Capability mode must be entered
explicitly; inherited descriptors and device grants retain authority until reduced.
New mechanisms must not be described as implemented until their tests pass.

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
implemented socket options. Datagram sockets, ancillary data and named connection setup are not implemented yet.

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
`3a677cd`; subsequent work remains a reviewable worktree change. Stage 3 still
needs descriptor passing with cycle handling/restrictions, datagrams, scoped
names and a service crash/restart demonstration. Stages 4–6 remain pending;
current tests are qualification of the implemented subset, not completion of
all six stages or full POSIX compatibility.
