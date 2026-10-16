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
A future irreversible capability mode restricts global name access. Init gives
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
Credentials, ownership enforcement, capability mode, IPC quotas and transfer are
still pending. Descriptor rights alone do not sandbox a process: it can still
open global paths, use other descriptors and invoke other process/device APIs.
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

Resume stage 1 with process credentials and ownership enforcement, including
fork/exec inheritance and audits of VFS, signals and device authority. Then add
capability-mode name restrictions and the resource/accounting contracts needed
for handle transfer and generation-safe asynchronous identities. General
revocation, shared memory and transports remain later stages; do not infer
sandboxing from the descriptor attenuation API.
