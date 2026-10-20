# Service execution contract and implementation scope

Status: copied/shared runtime, bounded client and production demo implemented,
with setup-failure, lifecycle and mixed-load coverage plus pinned whole-service
baselines, 2026-10-20. Protocol/state helpers have focused host coverage; the
dispatcher and fixed workers have guest integration coverage, including local wait
interruption, shared leases and service/client death. Detailed resident-memory/copy
attribution and longer sustained-tail studies remain. This is the first
software milestone of
[the kernel/userspace architecture](userspace-kernelspace-split.md), using the
existing [IPC](ipc.md), [descriptor authority](vfs.md#descriptor-authority), and
ordinary CPU-local EEVDF scheduler. It introduces no syscall,
priority donation, device grant, networking API, or filesystem implementation.

## First milestone

Build a bounded reference service with multiple clients and a fixed worker pool.
Use copied, pollable control records and shared bulk buffers. Demonstrate request
acceptance, execution, completion, cancellation, overload, disconnect, restart,
and reclamation before optimizing dispatch or introducing device DMA.

The initial test profile is four connections, two workers, and at most eight
outstanding accepted requests per connection. Each connection has separate input
and output shared objects, each containing eight 64-KiB slots. These are test
profile limits, not new kernel ABI limits; smaller profiles exercise exhaustion.
A worker has at most one executing request. The service creates no thread per
request or connection. Admission also enforces an aggregate service memory/request cap.

The copied-payload comparison uses at most 1 KiB inline per request/reply, leaving
space for headers within the existing 4096-byte record limit. Shared mode supports
the larger slot limit. Compare both modes at matching small sizes; label larger
shared-only measurements separately. Copied mode keeps the same request credit
and RELEASE lifecycle, with private result storage instead of shared slots.

The baseline operations are a bounded byte transform/checksum and a synthetic
counter operation whose commit can be observed by test instrumentation. The
counter is service-local and not durable across restart. It demonstrates uncertain
completion and cancellation semantics without touching storage or hardware.
Test gates can stop a request at defined transitions; production execution must
not depend on those gates.

First integrate with the existing userspace regression harness. Factor protocol
and runtime logic out of test orchestration so it can later run in a separate
embedded executable and with SELF_TESTS disabled. A general service manager and
kernel worker registry are unnecessary for this milestone.

## Connection authority, setup, and identities

A trusted launcher creates a service scope, delegates only needed rights, and
starts the service. Reuse `tunix_service_listen/connect/accept` with
`SOCK_SEQPACKET`, nonblocking endpoints, and close-on-exec flags. The service
publishes its listener before entering capability mode and drops device rights.
The existing channel authenticates connection-creation credentials through
`SO_PEERCRED`; user-supplied PID fields never authorize requests.

One dispatcher owns all control reads, writes, connection admission, and protocol
state. Workers share the process's descriptor table but do not concurrently read
control records. The dispatcher routes accepted work through private bounded
queues. This avoids treating a service PID as a particular worker or attempting
to pass anonymous endpoints with SCM_RIGHTS, which is currently unsupported.

Connection setup is a bounded HELLO/OFFER/READY exchange with a deadline. The
copied profile authenticates peers and negotiates slot/payload limits without
handles. Shared mode additionally implements these steps:

1. Authenticate the peer against launcher policy and agree on a protocol version,
   supported operations, limits, and a fresh service-instance generation.
2. The service creates fixed-size shared objects and transfers attenuated handles
   with SCM_RIGHTS. The client gets input MAP_READ/MAP_WRITE and output MAP_READ,
   STAT and TRANSFER under the current SCM_RIGHTS contract. The service maps
   input for reading and output for writing. Do not delegate seal, resize, or
   execute authority. Existing unrelated inherited authority must also be removed
   by the launcher.
3. Both sides validate object sizes, expected descriptor count, rights, slot
   geometry, and mapping success before READY. Reject MSG_TRUNC/MSG_CTRUNC or
   unexpected handles, closing every received handle on failure. No request is
   admissible until setup is complete.

Current SCM_RIGHTS requires TRANSFER on the source handle and carries its rights
snapshot to the receiver. This baseline therefore permits onward delegation of
the already attenuated shared-object rights; it cannot promise nondelegable
buffers. A peer can also retain inherited mappings. Treat those as real owning
references in teardown and quotas. Enforcing a nondelegable received handle would
require a separate transfer-API decision, not a cooperative promise that the
receiver will drop TRANSFER after receiving it.

The launcher supplies a monotonically increasing service generation for this
experiment. A private connection identity distinguishes connections to the same
instance. Each connection uses monotonically increasing nonzero 64-bit request
IDs and slot generations. Close/reconnect before any counter wraps; never reset a
live connection's IDs. These values prevent stale protocol references; they are
not cryptographic credentials or a substitute for endpoint authority.

Every control record carries a version, message kind and length, instance and
connection identities, and a request ID when applicable. Submission also carries
an operation, slot ID/generation, validated input/output bounds, and an optional
absolute monotonic start deadline. Specify fixed-width field encoding and reserved
fields in a versioned protocol header before implementation; do not transmit raw
pointers or rely on implicit C++ padding. All quantities are checked against
private negotiated bounds with overflow-safe arithmetic.

A valid SUBMIT ID must exceed the connection's last seen SUBMIT ID. IDs are
consumed even by a definitive admission rejection, so retry uses a new ID. An
old or duplicate SUBMIT is a protocol error and must never execute again.
CANCEL and RELEASE refer to existing IDs and follow the separate rules below.
Do not infer identity from an FD number or reused PID. New connections and
service instances get new objects; old handles are never retargeted.

## Request state and observable outcomes

Transport publication and service acceptance are distinct. Successful `sendmsg`
means a record entered the transport, not that a worker accepted or executed it.
The application may stop waiting without changing the service's request state.

| Service state | Owner and invariant | Allowed transition |
| --- | --- | --- |
| Preparing | Dispatcher holds connection/buffer references and provisional quota; metadata is validated and input copied into bounded private scratch | Reject without effect, or atomically accept |
| Accepted/queued | Private ledger entry, worker-queue entry, completion capacity, and buffer lease are all reserved | Worker claims execution, or cancellation/deadline/shutdown claims a no-effect terminal result |
| Executing | Exactly one worker owns execution; no second worker can claim the ID | Publish one terminal result after finishing all accesses to shared buffers |
| Terminal pending delivery | Private immutable status and bounded output exist; one final response is queued | Deliver final response or retire on disconnect |
| Delivered, awaiting RELEASE | No worker may access the slot; the service retains bounded ledger/slot ownership for client consumption | Matching RELEASE retires the lease and returns credit |
| Retired | Private references and charges are released; slot generation can advance | No further execution or completion for this request |

Acceptance is the atomic private transition that installs the ledger/queue entry
and all required reservations. It occurs after validation and the input snapshot,
before execution becomes possible. Reserve space for the ACCEPTED indication and
terminal response at that point. Ordered outbound records put ACCEPTED before the
terminal response for a given request; delivery of ACCEPTED is not a prerequisite
for execution. Different requests may complete out of order.

The observable terminal results distinguish:

- **DONE:** operation completed, with status and validated output length.
- **FAILED:** operation completed unsuccessfully. The operation defines whether
  any effect occurred; this is not a generic no-effect guarantee.
- **CANCELLED_NO_EFFECT:** cancellation won before execution started.
- **EXPIRED_NO_EFFECT:** the start deadline elapsed before execution started.
- **REJECTED_NO_EFFECT:** admission failed before acceptance; no worker or output
  lease remains. The client may reclaim that submission's slot immediately.

Once accepted, exactly one terminal outcome can be selected. Delivery can fail,
so this is not exactly-once delivery or exactly-once execution across restart.
If the connection disappears without a definitive terminal response, a submitted
request has an **unknown outcome**, including one for which ACCEPTED was never
received. Drain already queued records before interpreting transport EOF; a
validated terminal record that was received remains authoritative.

The client keeps a bounded request table keyed by connection and request ID.
Its submit/wait/release interface exposes a pending-request token whose lifetime
outlasts an individual wait call. Initially each client process has one event-loop
owner for its connection; concurrent application callers must serialize through
that owner rather than independently consuming the same control endpoint.
A local wait timeout or EINTR ends that wait only. It does not release its slot,
prove nonexecution, cancel the operation, or authorize automatic replay. The
caller may resume waiting, request cancellation, or abandon the connection.
Only DONTWAIT/EAGAIN before publication establishes that a submission was not
queued; an ambiguous interruption/termination is treated conservatively.

## Cancellation, deadlines, and release

CANCEL is an ordinary copied control record. The dispatcher and worker claim
serialize through the private request-state lock. If cancellation wins while
queued, remove the job and publish CANCELLED_NO_EFFECT. If the worker already
claimed it, the bounded operation continues and publishes its ordinary terminal
result. No pthread asynchronous cancellation or forced worker teardown is used.
Repeated CANCEL for a still-live ID is coalesced and cannot allocate new jobs or
response reservations. A terminal result is not overwritten by a later cancel.

The optional deadline is a latest-start deadline: check it when claiming queued
work under the same arbitration as cancellation. It is not a hard execution-time
limit or an EEVDF virtual deadline. Client wait deadlines are independent. A
future operation needing mid-execution cancellation must define its own safe
points and partial-effect semantics.

After receiving a terminal response for an accepted request, the client finishes
reading output and sends RELEASE with the matching request and slot generation.
Only then does the service return that slot/credit, after confirming no worker
reference remains. Until the release is processed, a new SUBMIT for that slot
cannot be accepted. The dispatcher preserves control-record order; a client may
queue RELEASE then the next generation's SUBMIT on the same connection.

Within a connection, repeated RELEASE for an already retired request is ignored
without changing credit; unknown future IDs or mismatched live slot generations
are protocol errors. Keep a monotonically advancing per-slot generation and the
connection's SUBMIT high-water mark so this does not require an unbounded history.
Late CANCEL for a retired ID likewise has no effect. Session/connection mismatches
always fail validation rather than accessing an old table entry.

## Buffers, trust, and accounting

The cooperative client writes an input slot before SUBMIT and leaves it unchanged
until terminal handling allows reuse. The service snapshots input into private
bounded storage before acceptance. A hostile client can race that copy, so the
snapshot may contain arbitrary mixed bytes: validate all interpreted content and
never use peer data as an unchecked address, length, or authority. The initial
transform treats payload as opaque bytes. A mapping that is read-only in the
service does not make the client's writable aliases immutable.

Output is published before its terminal control response, with explicit memory
ordering in the protocol helpers. The client reads only within the private
negotiated bounds and reported validated length. It cannot write the service's
output mapping through its attenuated handle. Do not use cross-process mutex
ownership to protect protocol state: robust owner-death recovery is not currently
implemented. Private worker-queue locks live only in the service process.

Kernel shared-object and transport quotas keep their existing ownership rules.
The service additionally accounts for setup reservations, active connections,
queued/executing requests, private snapshots, unsent responses, and terminal
results awaiting RELEASE. These remain charged until actual retirement. A timeout
must not make accounting disappear while a worker retains access.

Admission reserves the whole lifecycle's bounded storage, including final-response
capacity. ACKs, rejection responses, and cancellation traffic also have explicit
per-connection outbox limits. Stop accepting/reading more work when those limits
are reached; do not allocate an unbounded error queue. Malformed or persistently
non-reading peers can be disconnected under a documented bounded resource policy.
Other connections continue to receive a rotating, bounded dispatch opportunity.

Use fresh backing objects for every new connection, even if an old client retains
handles or mappings after disconnect. Local retirement can drop the service's
references, but does not revoke remote mappings or guarantee that the kernel
shared-object charge is immediately refunded. Tests must account separately for
service-owned resources and intentionally retained peer references.

## Waits, multiplexing, and worker dispatch

The initial dispatcher uses `poll` on the listener, connection control endpoints,
and a private completion-notification pipe. All network-facing terminology here
refers to existing local sequenced-packet IPC, not a network socket design.
Use DONTWAIT operations after readiness, handle EAGAIN, and request POLLOUT only
while a bounded outbox contains records. POLLHUP does not discard queued terminal
records; drain available input before final peer-loss handling.

Workers block on a private condition variable when no job is available. A worker
publishes completion to a bounded private queue and then writes a notification to
a nonblocking pipe. Queue state is authoritative; pipe bytes only prompt a scan.
If the pipe is full, an existing readable notification already covers the pending
scan. Never busy-retry a notification write or block holding the queue lock.
The dispatcher drains notifications and checks completion queues before its next
poll; race tests must verify publication against pipe drain and poll enrollment.

Dispatch rotates among connections and limits records processed per pass. Worker
selection uses a bounded per-connection rotation, so one client's backlog cannot
occupy every newly freed execution slot indefinitely. A blocked client outbox
must not block workers servicing other connections. Select concrete batch limits
in the implementation profile and record them with measurements.

This baseline uses copied control records deliberately: current `poll` cannot
observe a userspace ring's event counter, and WAIT64 cannot atomically wait for a
ring event or control-FD closure. Polling a shared-memory FD does not make its
contents a readiness source. Periodic timeout scans would hide the missing
notification contract and are not the default idle mechanism.

The existing standalone SPSC ring remains a comparison transport, with its own
single-producer/single-consumer and enrollment/recheck rules intact. Do not add a
second consumer or have a supervisor impersonate the dead producer's close path.
Before using direct rings for this multi-client lifecycle, separately specify a
race-safe aggregate notification/lifetime bridge, or a wait-set mechanism, and
prove idle closure and restart behavior. No such kernel API is required for the
first copied-control/shared-payload milestone. Its end-to-end measurements include
control syscalls; it does not claim a syscall-free request path.

## Disconnect, shutdown, and restart

EOF/shutdown describes the endpoint's lifetime, not an arbitrary process's life.
Inherited or duplicated descriptors can keep it alive. The launcher closes unused
fork-inherited endpoints and mappings, and the runtime prohibits concurrent
close/reuse of descriptors owned by the dispatcher. Abort uses endpoint shutdown
and local quiescence; closing an unrelated duplicate cannot cancel an admitted
poll that already pins the file description.

On peer loss, stop admissions, retire queued work without execution, and let
already executing bounded operations finish or reach their defined safe point.
Discard responses that can no longer be delivered. Release mappings only after
local workers and client-library operations have stopped accessing them. This
milestone has no DMA, so there are no device references to drain.

A clean service shutdown stops listening, rejects new admissions, and drains or
cancels queued work under the same rules before joining workers. A worker failure
that threatens private process state is treated as service failure; do not try to
recover a potentially held ordinary mutex by replacing that worker in place.

A dead service may never send a final message. Its clients wake through control
endpoint closure, preserve known terminal results, and classify remaining requests
as unknown. The supervisor waits for retirement before reusing the service name,
starts a new generation, and requires a new handshake and backing objects. An
old mapping or delayed completion never gains access to the new instance.
There is no automatic replay of uncertain operations. The synthetic counter test
must demonstrate why a request can commit even though the client receives no reply.

## Scheduler compatibility

All dispatcher and worker threads use ordinary EEVDF admission, wake, block,
preemption, and retirement. Execution is charged to the executing service thread,
including its ordinary syscall work under existing accounting rules; clients do
not donate budgets. Do not create extra workers or renew requests to evade debt.
The fixed pool bounds the service's runnable participants, but does not establish
per-process CPU quotas or equal shares among services with different thread counts.

Preserve wait queue -> thread -> run queue lock order, current affinity, and the
rule that an active stack cannot be queued on another CPU. No queue spinlock,
private request-state lock, or retained VM pointer spans IPC, allocation, or a
blocking wait. Prepare resources, publish state, and perform notification/cleanup
outside the appropriate short lock scope. The userspace dispatcher releases its
request lock before copying payload or invoking potentially blocking library APIs.

`FairPolicy::advance/begin/stop/wake` already accounts elapsed execution and
preserves the ready/blocked/delayed distinctions. Handoff experiments must later
respect service debt, virtual deadline eligibility, unfinished requests, and
bounded protection. This milestone does not modify those functions, force worker
migration, or add a kernel table mapping endpoints to worker TIDs.

## Code-backed gap analysis

The original source audit found that `userspace/tests/services.cpp` used four
client threads in one process, with a server worker holding each connection.
The new `userspace/tests/service_execution.cpp` exercises copied/shared payloads
with four independent client processes and selected shared-lease crash/restart
cases; the original regression is retained separately.
The table records the original gaps; implemented slices and validation are tracked
below it.

| Contract area | Existing implementation and evidence | Work for this milestone |
| --- | --- | --- |
| Discovery, authority, endpoint lifetime | [services.cpp](../kernel/ipc/services.cpp): `service_listen/connect/accept`, `release_listener`; [service tests](../userspace/tests/services.cpp) cover scope isolation, backlog, credentials, crash/restart | Reuse; add handshake, supervisor generations, independently exiting clients and setup rollback |
| Copied control and handles | [transport.cpp](../kernel/ipc/transport.cpp): `socket_message`, `socket_message_header`, `socket_shutdown`, readiness; [vfs.cpp](../kernel/fs/vfs.cpp): `get_transfer`; [rights tests](../userspace/tests/ipc_rights.cpp) exercise SCM_RIGHTS and attenuation | Reuse seqpacket; validate malformed/truncated setup, descriptor counts and rights; TRANSFER propagates, so do not promise nondelegation; do not transfer endpoints |
| Shared payloads and seals | [shared_memory.cpp](../kernel/ipc/shared_memory.cpp), [shared-memory tests](../userspace/tests/shared_memory.cpp) | Build per-connection pool/lease protocol; no new memory object or general revocation primitive |
| Multiple descriptor waits | [poll.cpp](../kernel/ipc/poll.cpp): `wait_descriptors` pins files and subscribes before waiting, unsubscribes before releasing | Reuse for control and worker notification; add lifecycle and backpressure integration tests |
| Shared-ring waits | [ring.cpp](../userspace/libc/ring.cpp), [ring API](../userspace/include/tunix/ring.h), [ring tests](../userspace/tests/ring.cpp) | No pollable aggregate/death bridge exists; defer direct-ring service multiplexing and preserve current API |
| Bounded hardware waits | [wait.cpp](../userspace/libc/wait.cpp): `brief_wait`, `park64`, `wake`; [futex.cpp](../kernel/proc/futex.cpp) | Reuse qualification and operation policy; do not add an independent service busy-wait loop |
| Requests and worker ownership | [service tests](../userspace/tests/services.cpp) have version/generation/ID records and a crash gate | Add private state machine, bounded rotating dispatch, acceptance/terminal reservations, cancellation arbitration and RELEASE |
| Process exit and resources | [userspace.cpp](../kernel/proc/userspace.cpp) drops the retiring process's file-table reference before waitable status; existing service test checks name reuse | Add shared-pool/in-flight retirement tests, retained-reference accounting and inherited-FD cases |
| Scheduler contracts | [fair_policy.cpp](../kernel/proc/fair_policy.cpp), [wait.cpp](../kernel/proc/wait.cpp), [thread.cpp](../kernel/proc/thread.cpp); [policy tests](../tests/fair_policy_test.cpp) | No new scheduler mechanism; add composed service fairness/progress coverage |
| Packaging and measurements | [service scaffold](../userspace/services/README.md), [test targets](../mk/tests.mk), [IPC benchmark runner](../tools/ipc_benchmark.py) | Factor reusable userspace code, add focused test/benchmark integration and whole-service accounting; existing ring counters are not whole-system counts |

No required kernel ABI gap has been identified for the first milestone. A failing
composition test may expose a concrete kernel bug; fix that narrowly rather than
adding speculative scheduler or wait-set infrastructure. A direct-ring lifecycle
bridge is an explicit later design gap, not an implemented capability.

## Acceptance-test matrix

Extend existing tests and add deterministic transition gates under SELF_TESTS.
Use gates/barriers and resource assertions rather than arbitrary sleeps to claim
race coverage. The cases below are required new integration coverage, not implied
by the existing broad suite's pass markers.

| ID | Scenario | Required observation |
| --- | --- | --- |
| S01 | Valid handshake; wrong version, geometry, rights, missing/extra handles, MSG_CTRUNC; allocation failure at each setup stage | Only valid peers reach READY; rejected setup closes all local/queued ownership and restores charges when references are gone |
| S02 | Distinct client processes, repeated connect/disconnect, capacity+1 client | Fixed worker count and connection/resource bounds; explicit rejection/backpressure; admitted peers continue |
| S03 | Many outstanding requests, out-of-order completion, duplicate IDs, wrong connection/generation, stale slot | Correct correlation; no duplicate execution or cross-connection access; malformed peers isolated |
| S04 | Gate before acceptance, after acceptance, after worker claim and after commit | Transport send and ACCEPTED have distinct meanings; death without terminal response yields unknown, including the committed-without-reply case |
| S05 | Cancellation races worker claim; repeated cancellation; cancellation after terminal/release | Exactly one terminal outcome; CANCELLED_NO_EFFECT proves no operation began; no duplicate credit or unbounded replies |
| S06 | Start deadline races claim; client wait timeout/EINTR before or after acceptance | No late start after service expiry wins; local wait termination leaves ownership intact; late valid completion can still be collected |
| S07 | Fill job queues, response outbox and completion pipe; client stops reading/releasing | Bounded storage and worker count, no lock-held blocking/busy retry, other clients progress, credit restored only at retirement |
| S08 | Publish completion around notification drain and poll enrollment; worker goes idle as new work arrives | No lost wakeups; idle service parks without periodic scanning; all accepted bounded work eventually resolves with live cooperative peers |
| S09 | Client dies or shuts down while preparing, queued, executing or reading output | No use-after-unmap or double release; queued work retired; active worker retains backing until its last access |
| S10 | Service killed with requests in each phase, then restarted under the same name | Old handles close without retargeting; new handshake/objects/generation required; unknown requests are not replayed |
| S11 | Duplicate/inherited control FD and shared-object reference held past owner exit | EOF and quota release follow actual references; no false promise of process-death notification or remote-map revocation |
| S12 | Client mutates input/metadata, attempts output write, submits overflow bounds | Memory safety and authority preserved; arbitrary snapshot bytes cannot become unchecked pointers; no immutable-input claim |
| S13 | Duplicate/late RELEASE, slot reuse before release, near-wrap IDs/generations, close racing library users | Credit remains exact; no stale access; reconnect before wrap; local quiescence precedes unmap |
| S14 | One CPU; two CPUs; AUTO with wait features masked; PARK diagnostic profile | Progress without hardware waits, bounded fallback, same lifecycle semantics; no unavailable backend counted as coverage |
| S15 | Busy client, sparse client, and unrelated runnable work with fixed thread counts | All make progress; dispatch rotates within stated batch bounds; record service distribution/tail latency without inventing CPU-share guarantees |
| S16 | Repeated clean shutdown, failure/restart, quotas exhausted then references released | Request/pool/FD/thread accounting returns to the defined baseline; deliberately retained peer mappings remain charged |
| S17 | SELF_TESTS=0/SCHED_DEBUG=0 build running the reference interaction | Protocol and cleanup work without gates/counters; normal init/Bash behavior remains unchanged unless explicitly selecting the demo |

Run functional profiles sequentially with one and two guest vCPUs. Performance
profiles use two vCPUs on the N100, with no concurrent builds/stress and verified
vCPU/helper affinity. Do not run the opt-in queued-spinlock host stress test.
Require existing userspace IPC/VM/CET markers plus new per-case service markers;
a kernel bring-up marker alone is insufficient. Scope host model tests to the
production request-state/credit helpers, not a duplicate implementation.

Measure setup separately from steady-state operation and teardown. Record control
record and payload sizes, outstanding depth, worker/batch limits, copied vs shared
payload mode, backend qualification, latency distributions, throughput, syscall/
wake counts, per-participant CPU time where available, and memory high-water use.
Report dispatcher, workers and clients rather than only the caller. The baseline
with copied control includes its syscalls even when shared payload avoids large
transport copies. Guest CPU-time/host residency and functional/timing evidence
remain distinct. No numerical latency improvement is an acceptance prerequisite
for establishing the lifecycle contract.

## Bounded implementation slices

Implemented placement: protocol/state helpers under
`userspace/services/reference/` and tests of those same helpers in
`tests/service_state_test.cpp`. `make test-service-state`, also included in
`make test`, runs the focused ASan/UBSan tests and compiles the helpers with
freestanding userspace flags. The helpers now run in init's guest regression
sequence with the copied/shared runtime.
See [their ownership/accounting contract](../userspace/services/README.md).

The host tests cover malformed/unaligned/truncated records, identity/bounds checks,
preparation rollback, both serialized claim/cancel orderings, start-deadline
boundaries, exactly one terminal selection, ACK-before-final delivery, retained
credits until RELEASE, aggregate exhaustion across connections, out-of-order
completion, stale IDs/generations, counter overflow, and disconnect in each phase.
They do not establish process-failure, notification, shared-memory ordering or
scheduler fairness coverage from S01–S17. No QEMU/performance claim follows from
these host state-machine tests.

Composed runtime regressions now live in
`userspace/tests/service_execution.cpp`, with the reusable runtime beside the
helpers. `make test-service-execution` builds a separate image and requires the
new service marker plus existing VM/CET/IPC coverage through the keytest prompt.
The full userspace target also requires that marker. `/bin/service-demo` is a
separate selectable executable; production targets reuse the bounded smoke runner
for BIOS/OVMF. The benchmark runner reuses verified affinity handling and keeps
generated evidence under BUILD_DIR. The demo does not replace normal Bash startup.

1. Implemented: versioned private protocol/state/credit helpers with focused
   state-machine tests for acceptance, claim/cancel, terminal, RELEASE, overflow
   and rollback. Runtime synchronization, actual storage and transport remain
   the caller's responsibilities.
2. Implemented: dispatcher and fixed workers using current seqpacket/poll/private
   condition/pipe mechanisms, copied setup and payloads, bounded rejection outbox,
   rotating dispatch, cancellation/expiry, completion enrollment and clean shutdown
   regressions. The bounded `ServiceClient` now owns request/slot correlation,
   timeout/EINTR tokens, cancellation, release and unknown outcomes. Low-level
   protocol stress cases still explicitly manage their own request tables.
3. Implemented: attenuated shared pools and leases, shared client timeout/EINTR
   and restart semantics, executing-client death, setup rollback and retained
   mapping/object accounting, plus inherited control FDs surviving owner exit.
   Busy/sparse clients and unrelated runnable work now have composed progress
   coverage. Setup resource failures are injected before each pool creation/sealing/
   mapping/attenuation operation and dispatcher snapshot allocation; exact object
   and descriptor capacity is restored.
4. Implemented: selectable reference executable and bounded production BIOS/OVMF
   targets. Whole-service measurements under PERF_TESTS now include pinned
   copied/shared samples, transport-call/byte counters, scheduled guest time and
   mixed-client progress/tails. See [baseline results](service-benchmark.md).
   Detailed memory/copy attribution and longer sustained-tail experiments remain
   before proposing direct-ring multiplexing or scheduler handoff.

Kernel changes are limited to defects established by these tests. Socket
integration remains deferred to network-stack design. PCI/IOMMU/DMA and scheduler
handoff/donation remain subsequent, independently reviewed work.

## Copied-runtime qualification

The copied profile fixes storage at four connection slots and at most eight 1-KiB
input/output pairs per connection, with two workers by default. It allocates no
per-request storage. A private mutex serializes admission, worker claim, terminal
publication and retirement. The ledger itself supplies bounded job and completion
storage. Dispatch handles at most four input and four output records per connection
per pass, rotates its starting connection, and admits at most four connections per
pass. Workers independently rotate connections and slots. No scheduler ABI changed.

The copied regression covers setup expiry, instance mismatch, forbidden ancillary
handles, connection capacity+1, four independent clients and 512 pipelined
transforms, queued cancellation versus already claimed execution, latest-start
expiry, duplicate RELEASE and slot reuse. It fills a rejection outbox while another
connection cancels work, stops the service with two executing workers and queued
work, and gates completion publication after notification drain and immediately
before poll enrollment. It checks that all logical request/byte/response charges
return to zero after joining workers. It does not measure exact kernel/allocator
page reclamation. Additional shared-lease cases are documented below.

Another test deliberately releases before consuming replies, filling the kernel's
byte queue independently of request credits. Current seqpacket POLLOUT promises
space for a small record, not a full reply. With the sole sender owning the
endpoint, a first-send EAGAIN after POLLOUT triggers bounded connection teardown.
This avoids an immediate POLLOUT/EAGAIN loop. Ordinary record-count backpressure
keeps the pending outbox and parks. Non-reading peers otherwise retain only bounded
storage; there is no established-session eviction timer. Client-side queued terminal
records are drained before EOF and remain valid after this disconnect.

Validation on the N100 uses sequential one- and two-vCPU KVM runs through the
keytest prompt, including existing VM/CET/IPC markers. The one-vCPU profile masks
WAITPKG; no hardware-wait timing claim is made. Host protocol/state tests use
ASan/UBSan. The runtime also compiles with SELF_TESTS=0, which excludes test
callbacks; the separate production demo now exercises S17.
Commands:

```sh
make test-service-state
make -j2 test-service-execution
make -j2 test-service-execution SERVICE_TEST_WAIT=waitpkg
make -j2 test-service-execution SERVICE_TEST_WAIT=park USER_TEST_CPU=host,migratable=off,waitpkg=off
make -j2 test-service-execution SERVICE_TEST_CPUS=1 USER_TEST_CPU=host,migratable=off,waitpkg=off
```

During architecture development, the explicit hardware profile is required on a
supporting host, alongside AUTO/fallback coverage. `SERVICE_TEST_WAIT=waitpkg`
requires common-TSC and CPL3 qualification, forces the qualified libc backend for
all service participants, and checks worker hardware-attempt counters with zero
PAUSE fallback. Counters are reset after worker startup and just before dispatcher
execution; startup qualification cannot satisfy the workload counter requirement.
The runner requires the selected profile's completion marker and fails on missing
qualification or execution. Diagnostic counters are enabled by SELF_TESTS or PERF_TESTS. Explicit
selection does not change production AUTO's operation-specific WAITPKG policy.

Use `SERVICE_TEST_WAIT=mwaitx USER_TEST_CPU_PM=1` on a supporting AMD host with
compatible QEMU. That profile is available but has no execution evidence on the
N100. Do not force unsupported CPUID features or modify the vanilla Intel checkout.
Both hardware profiles require two or more CPUs because one-CPU libc waits park.

On 2026-10-19, sequential two-vCPU KVM runs on the N100 passed the full service
regression and reached the keytest prompt with these profiles:

| Profile | Worker hardware attempts | Dispatcher hardware attempts | PAUSE attempts | Result |
| --- | ---: | ---: | ---: | --- |
| Explicit WAITPKG | 1203 | 155 | 0 | Common-TSC/CPL3 qualified; passed |
| PARK, WAITPKG masked | 0 | 0 | 0 | Futex fallback passed |
| AUTO | 1698 | 4 | 845 | Qualified WAITPKG plus operation-specific PAUSE passed |

These are helper-attempt counts, not retired-instruction counts or performance
measurements. Reusing the required-WAITPKG image with `waitpkg=off` failed at
`required hardware wait qualification`, as intended. Local logs are
`build/service-waitpkg.log`, `build/service-park.log`, `build/service-auto.log`,
and `build/service-waitpkg-masked.log`; generated logs are not committed.
The GPR audit and a `SELF_TESTS=0 SCHED_DEBUG=0` runtime compilation also passed.

The bounded implementation and its ownership API are described in
[the service README](../userspace/services/README.md). Setup rollback and mixed-client measurements now have additional coverage below;
this is not an exhaustive fault-injection or whole-kernel accounting claim.

## Copied-client qualification

`userspace/services/reference/client.{hpp,cpp}` adds a single-owner connection
with eight fixed pending entries and private result storage. Tokens correlate
instance, connection, request, slot and generation. Local wait timeout/EINTR
preserves ownership; callers can wait again, cancel, or explicitly abandon. A
successful submit means a token exists, not that acceptance or execution occurred.
There is no automatic retry after an ambiguous send and no reconnect/replay.
See the [client API contract](../userspace/services/README.md#client-ownership)
for errors, output lifetime, bounded dispatch and RELEASE ordering.

Gated guest cases cover waits before/after ACCEPTED, local timeout and real signal
EINTR, late completion, coalesced cancellation, service start expiry, table
capacity, rejection without generation advance, and stale tokens after reuse.
Crash cases kill the service after counter commit but before terminal publication,
preserve a different terminal queued before EOF, and restart under the same scope
and name with a fresh instance. Missing ACCEPTED is also classified as UNKNOWN.
A synthetic peer verifies rejection of early terminal, foreign identity, stale
generation, oversized output and duplicate ACCEPTED records. These establish
selected copied-mode S03–S06/S10/S13 cases, not the full shared-buffer or
retained-reference matrix. No new kernel/scheduler interface was needed.

On 2026-10-19, the expanded suite passed sequential two-vCPU KVM runs with explicit
WAITPKG, masked PARK and AUTO. WAITPKG qualified at CPL3 and recorded 1309 worker
and 237 dispatcher hardware-helper attempts with zero PAUSE fallback. PARK
recorded no hardware/PAUSE attempts. Logs are `build/service-client-waitpkg.log`,
`build/service-client-park.log` and `build/service-client-auto.log`. These counts
establish functional path coverage, not performance.

One-vCPU AUTO with WAITPKG masked also passed with zero hardware/PAUSE attempts
(`build/service-client-one-cpu.log`). The client/runtime compiled with
`SELF_TESTS=0 SCHED_DEBUG=0`, the host protocol/ledger ASan/UBSan tests passed,
and the VM targets passed the production GPR audit. That earlier compilation alone
did not establish S17; the later selectable demo
provides production execution evidence below.

## Shared-pool qualification

`pool.{hpp,cpp}` implements fixed anonymous per-connection input/output objects,
exact attenuation and OFFER transfer, receiver validation and mapping rollback.
`run_service` and `ServiceClient::connect_shared` compose it with the existing
ledger and copied control records. `run_copied_service` and `CopiedClient` remain
source-compatible aliases. Shared mode supports eight slots of up to 65536 bytes;
stride is page-rounded and never taken from peer-provided offsets. Private input
snapshots are allocated during setup and populated before acceptance. The default
request budget is 32 requests, 8 MiB of logical reserved bytes and 64 responses;
setup is independently bounded to four connection slots. Maximum per-connection
pool storage is 1 MiB shared plus 512 KiB private snapshots, excluding the fixed
server object and kernel descriptor/mapping overhead.

The service retains an executing ledger entry as the worker's mapping lease.
Only after its last access and ledger retirement may the dispatcher unmap/free
outside the private mutex. Client mappings remain owned by the client object
through EOF and known result consumption. Local cleanup never revokes remote
aliases. Read [the pool ownership contract](../userspace/services/README.md#shared-pools-and-leases)
for explicit publication ordering, handle rights and remaining limits.

The guest suite repeats timeout/EINTR, cancellation, expiry, overload, stale-token,
service-kill and same-name restart cases with shared payloads. Four independent
clients pipeline 64 transforms of 64 KiB through all eight slots. Separate cases
verify an actual output write fault and denied writable mmap/mprotect, input
mutation after the service snapshot, missing/extra/CTRUNC handles, excessive rights,
wrong size, aliased input/output, invalid/truncated offers, partial creation under
quota exhaustion, and OFFER timeout without READY. An independent client is killed
with two workers executing and one queued request: the queued request never runs,
executing workers retain both objects, and exact object quota returns at quiescence.
Old mappings remain charged after service exit and cannot alter fresh connection
objects. Dropping the final references restores the measured object-quota baseline.
These are object and logical-request accounting checks, not exact whole-kernel
physical-page accounting or complete S01–S17 coverage.

On 2026-10-19, explicit WAITPKG passed on two-vCPU N100 KVM with common-TSC/CPL3
qualification, 1663 worker and 181 dispatcher hardware-helper attempts and no PAUSE
fallback (`build/service-shared-waitpkg.log`). Masked PARK passed with zero hardware
or PAUSE attempts (`build/service-shared-park.log`). These are functional runs,
not affinity-controlled performance comparisons. MWAITX execution still awaits AMD.
Two-vCPU AUTO and one-vCPU AUTO with WAITPKG masked also passed
(`build/service-shared-auto.log`, `build/service-shared-one-cpu.log`). The latter
recorded no hardware or PAUSE attempts. Updated protocol/ledger host tests passed
ASan/UBSan; pool/runtime/client compiled with `SELF_TESTS=0 SCHED_DEBUG=0`. All VM
targets passed the GPR audit. See the subsequent S17 execution evidence below.

## Inherited endpoint and production demo qualification

The inherited-endpoint regression forks a holder after a shared client submits
three requests. The original client exits; its descendant then submits a fourth
request on the same connection. A dispatcher acceptance gate confirms the endpoint
remains live without relying on a quiet timeout. Only the final holder's exit
produces EOF. Two executing requests retain the pools until their last access;
two queued requests retire without execution. Init adopts/reaps the holder, and
logical credits and the original object-quota baseline return after workers join.
This covers the reference-lifetime distinction in S11, without process-death
notification or remote-map revocation.

`/bin/service-demo [copied|shared|both]` is a separately embedded static PIE.
It launches one confined service and independent clients for the selected modes.
Each client performs sixteen transforms and one counter operation. The supervisor
checks results and statuses, closes its shutdown pipe, joins the service's two
workers and validates empty logical credits. It discards unrelated inherited
handles before setup; clients close supervisor pipe handles. Every invocation
has a fresh scope with one service instance, without replay or restart.
`SERVICE_DEMO=1` selects it before the usual Bash/keytest launch; the default zero
preserves normal startup. It can also be invoked from Bash directly.

`make -j2 test-service-demo` and `test-service-demo-uefi` force SELF_TESTS=0,
SCHED_DEBUG=0 and PERF_TESTS=0, reuse the bounded smoke runner, and require both
client completion markers, service shutdown, init's successful reap and the
keytest prompt. Test gates, diagnostic wait overrides and attempt counters are
absent; production uses libc AUTO. Explicit hardware-path evidence comes from the
separate instrumented suite, not from the production boot alone. The ordinary
production demo verifies operation/credit counts, not physical-page accounting.

Validation on 2026-10-19 used sequential N100 KVM runs. The inherited-endpoint
suite passed with explicit WAITPKG (1821 worker and 304 dispatcher hardware-helper
attempts, zero PAUSE fallback) and with WAITPKG masked under PARK. Logs are
`build/service-endpoint-waitpkg.log` and `build/service-endpoint-park.log`.
The production demo passed BIOS and OVMF, plus BIOS with WAITPKG masked, all with
two vCPUs and both clients completing 34 total operations. Logs are
`build/service-demo-bios.log`, `build/service-demo-uefi.log` and
`build/service-demo-masked.log`. ELF inspection confirms a PIE with the SHSTK
property and no diagnostic wait override/counter symbols. These close the
implemented S11 case and S17 interaction; they do not establish the complete
failure matrix or whole-service performance. One-vCPU AUTO with WAITPKG masked
also passed (`build/service-endpoint-one-cpu.log`), as did the host ASan/UBSan
protocol/ledger tests and GPR audits. The BASH=1 embedded namespace branch was
compiled separately; no new interactive Bash execution claim is made here.

## Mixed-client progress qualification

The guest regression now runs an eight-request pipelined busy client alongside a
sparse client with one outstanding counter request and an unrelated compute
thread. Each client owns its own connection and event loop. The compute thread
makes no service calls, sleeps or voluntary yields; it publishes progress once
per bounded arithmetic batch. The busy client stays active until at least sixteen
sparse requests finish and both other participants advance during the observation
interval. An absolute five-second deadline bounds that interval. All participants
join before shutdown, and accepted/completed counts, counter effects, the maximum
of nine outstanding requests and empty final credits are checked exactly.

Both copied and shared modes run with a fixed dispatcher, two workers and three
client-process threads. These are functional progress checks, not timing samples
or a CPU-share guarantee. The existing rotating worker selection and four-record
per-connection dispatcher batches were inspected and required no change. A passing
run does not prove a latency bound under arbitrary load. The separate
[pinned benchmark](service-benchmark.md) now
records sparse-client latency and busy-client/compute progress; longer sustained
tail characterization remains.

On 2026-10-20, the expanded suite passed sequential N100 KVM runs with two CPUs
under explicit WAITPKG, masked PARK and AUTO, plus one CPU with WAITPKG masked
under AUTO. All reached the keytest prompt and passed the production GPR audit.
The WAITPKG run qualified common TSC/CPL3 and recorded 1981 worker and 223
dispatcher hardware-helper attempts with zero PAUSE fallback. Masked PARK and
single-CPU AUTO recorded no hardware or PAUSE attempts. Logs are
`build/service-progress-waitpkg.log`, `build/service-progress-park.log`,
`build/service-progress-auto.log` and `build/service-progress-one-cpu.log`.
These aggregate suite counters establish backend execution, not performance or
per-case instruction counts.

## Setup failure and notification saturation qualification

SELF_TESTS-only fault injection fails each of eight pool-creation resource steps:
creating and sealing each object, mapping each alias, and attenuating each handle.
Receiver tests also fail the first and second mapping after real descriptor
transfer, with source references already dropped. Existing resources are real;
the selected operation returns a simulated ENOMEM before execution. Each failure
must leave an empty reusable pool and restore both the shared-object quota and
available descriptor count. This catches retained mapping references after a
second-map failure as well as leaked descriptors. The separate existing ENFILE
case continues to exercise actual kernel quota exhaustion.

A dispatcher snapshot-allocation failure occurs after both pools have been mapped.
It rejects setup while a copied peer continues to execute, and clean shutdown
restores descriptor/object capacity. Injection state and callback fields are
absent when SELF_TESTS=0. These cases validate rollback, not every possible kernel
allocation failure or physical-page accounting.

The completion-enrollment test also holds the dispatcher after notification drain,
then fills the actual nonblocking notification pipe before a worker publishes its
one-byte wake. The ordinary write must hit EAGAIN exactly once. Resuming the
dispatcher still delivers the authoritative ledger result and reclaims credits.
This tests real pipe saturation without relying on probabilistic background load.

Startup tests also use actual kernel quotas in isolated child processes. After
warming libc's permanent retirement helper, task limits admit zero or one of the
two service workers. Both EAGAIN paths must join any worker that started and
restore the original process task count and charged task bytes. A separate case
leaves just one descriptor slot, forcing notification-pipe creation to fail with
EMFILE. It verifies descriptor rollback and listener-name retirement. The helper
itself remains part of the explicit baseline; this is not a claim that libc caches
or all kernel memory disappear after each invocation.

The final expanded suite passed sequential N100 KVM profiles on 2026-10-20:
two-vCPU explicit WAITPKG, AUTO and WAITPKG-masked PARK, plus one-vCPU masked
AUTO. WAITPKG qualified and recorded 2052 worker and 269 dispatcher hardware
attempts with zero PAUSE fallback. The masked PARK and single-CPU runs recorded
no hardware/PAUSE attempts. Every run required startup/setup rollback, mixed-client
progress, inherited endpoint and existing IPC/VM/CET markers through keytest.
Logs are `build/service-final-waitpkg.log`, `service-final-park.log`,
`service-final-auto.log` and `service-final-one-cpu.log` under `build/`.

Two-vCPU AUTO with WAITPKG masked also passed, recording zero hardware attempts
and 2883 PAUSE attempts (`build/service-final-masked-auto.log`). Final production
demo boots passed BIOS, OVMF and masked-WAITPKG BIOS on two CPUs
(`build/service-final-demo-bios.log`, `service-final-demo-uefi.log` and
`service-final-demo-masked.log` under `build/`). Symbol inspection confirms no
fault-injection or benchmark/wait-diagnostic symbols in the production demo.
Host protocol/state sanitizer checks, benchmark evidence-rejection tests, GPR
audits and source formatting checks passed. No kernel ABI or wait policy changed.

## Coverage index for the software milestone

These are bounded observations tied to the tests, not a claim to exhaustively
explore every interleaving or kernel allocation site. The implementation continues
to use the scheduler and descriptor/VM contracts described above.

| Cases | Current evidence |
| --- | --- |
| S01–S02 | Host malformed wire/geometry validation; guest authentication, bad/extra handles, capacity+1, setup expiry, eight pool resource failures, both receiver mapping failures, snapshot failure and independent copied/shared clients |
| S03–S06 | Host state/credit arbitration and wrap checks; gated claim/cancel/expiry; client token correlation, timeout/EINTR retention, malformed replies, loss before ACK and loss after counter commit |
| S07–S08 | Bounded job/rejection/byte pressure, actual full notification pipe, completion after drain and before poll, repeated worker parking/wakeup |
| S09–S12 | Executing client death, queued retirement, service kill/restart without replay, inherited endpoint, retained pool quota, private snapshots, output write fault and mapping/rights rejection |
| S13 | Stale/duplicate RELEASE and slot reuse, host near-wrap transitions, owner-only client API and explicit quiescent pool reset; concurrent calls on one client remain unsupported |
| S14 | Two-vCPU AUTO, explicit WAITPKG and masked PARK; one-vCPU masked AUTO; MWAITX is implemented but awaits an AMD host |
| S15 | Bounded copied/shared busy/sparse/compute progress and two pinned baseline runs with overlapping progress and latency samples; no general latency or CPU-share guarantee |
| S16 | Exact logical credit and shared-object/descriptor recovery, retained-reference accounting, real partial worker/pipe startup failure with process task/byte recovery, repeated independent benchmark lifecycles |
| S17 | Separate production executable, SELF_TESTS=0/SCHED_DEBUG=0/PERF_TESTS=0 BIOS/OVMF interaction, unchanged default init selection |

The software-service baseline is now in place. Detailed resident-memory/copy and
page-fault attribution, longer sustained tail studies, AMD measurements and any
optional handoff experiment remain separate follow-ups. Device protection,
PCI/IOMMU/DMA and networking remain the later architecture stages; this milestone
adds no device authority or scheduler ABI.

## Setup wire format, version 1

HELLO=7, OFFER=8 and READY=9 are 48-byte little-endian records. The first 24 bytes
use the request header's version/kind/length/instance/connection offsets. At offsets
24 and 28, 32-bit fields specify slot count (1..8) and payload limit (1..1024
for copied mode, 1..65536 for shared mode). Offset 32 contains operation mask 3
(transform and counter); offset 36 contains transport mode 1 (copied) or 2
(shared). The eight bytes at offset 40 remain reserved zero. Shared stride is
derived privately as the payload limit rounded up to 4096 bytes; each of the
two objects must have exactly `slots * stride` bytes.
HELLO names the expected instance with connection zero. OFFER supplies a fresh
nonzero connection identity and may reduce the offered slot count to server policy.
READY must echo the offered identities and geometry exactly. Unknown modes, flags,
operations, extra bytes and truncated records are rejected. Only shared OFFER
carries ancillary handles: exactly input then output, with attenuated rights,
seals, sizes, distinct object identities and mappings checked before READY.
Every other message rejects handles, including copied OFFER.
Setup timeouts are absolute monotonic deadlines, independent of request deadlines.
The default deadline is two seconds; the regression uses 500 ms for expiry coverage.
`pool.cpp` implements transfer validation/rollback and shared mapping ownership.

## Private post-READY wire format, version 1

The first helper slice encodes an 80-byte little-endian header followed by exactly
`inline_size` opaque bytes. It does not cast the buffer to a C++ structure and
accepts unaligned input. This is private service protocol, not a syscall ABI.
The HELLO/OFFER/READY exchange is specified above; request records may only be
used after setup. Shared requests/terminals have no inline flag or payload;
lengths refer to the selected slot in the private negotiated pool geometry.

| Byte offset | Width | Field |
| --- | --- | --- |
| 0 | 2 | Version, currently 1 |
| 2 | 2 | Kind: SUBMIT=1, CANCEL=2, RELEASE=3, ACCEPTED=4, TERMINAL=5, REJECTED=6 |
| 4 | 4 | Total record length, including inline bytes |
| 8 | 8 | Nonzero service instance generation |
| 16 | 8 | Nonzero connection identity |
| 24 | 8 | Nonzero request ID |
| 32 | 8 | Nonzero slot generation |
| 40 | 4 | Slot index, below the negotiated count (at most 8) |
| 44 | 4 | SUBMIT operation (transform=1, counter=2) or TERMINAL outcome (done=1, failed=2, cancelled=3, expired=4); otherwise zero |
| 48 | 4 | SUBMIT input length; otherwise zero |
| 52 | 4 | SUBMIT output capacity or TERMINAL output length; otherwise zero |
| 56 | 8 | Absolute monotonic latest-start deadline; zero unless enabled |
| 64 | 4 | Flags: bit 0 enables start deadline on SUBMIT, bit 1 selects inline payload on SUBMIT/TERMINAL |
| 68 | 4 | Inline payload length, at most 1024; zero without the inline flag |
| 72 | 8 | Reserved, must be zero |

Shared input/output begin at the start of their respective slot; this version
does not accept arbitrary byte offsets. Each length is bounded by 65536 and by
the private negotiated slot size. Inline SUBMIT requires the input length to
equal the trailing payload length and output capacity at most 1024. Inline
TERMINAL requires output length to equal trailing payload length. Cancelled and
expired results have zero output. CANCEL, RELEASE, ACCEPTED and REJECTED have no
payload, code or flags; REJECTED means admission failed without effect. Unknown
kinds/flags, nonzero reserved fields, identity mismatch and length mismatch fail
decoding without modifying its output. Encoding writes only the header; callers
must copy the validated payload and handle transport truncation/ancillary data.

The ledger separately validates negotiated bounds and monotonic SUBMIT IDs.
Clients must additionally correlate terminal/ACK keys and bound reported output
against their pending request. The codec does not authenticate wire identities,
establish memory ordering for shared payloads, or replace endpoint authority.
