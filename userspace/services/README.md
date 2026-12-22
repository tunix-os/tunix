# Userspace service components

The userspace runtime follows the
[service execution contract](../../docs/service-execution.md).

| Component under `reference/` | Responsibility |
| --- | --- |
| `protocol.{hpp,cpp}`, `state.{hpp,cpp}` | Versioned post-READY records and the bounded request ledger. |
| `runtime.{hpp,cpp}` | Authenticated setup, copied-control dispatcher and fixed worker pool. |
| `client.{hpp,cpp}` | Pending request tokens for copied and shared payloads. |
| `pool.{hpp,cpp}` | Attenuated shared objects, mappings and OFFER transfer/validation. |

`make test-service-state` runs the freestanding helpers under ASan/UBSan and
compiles them with native userspace flags. It is also part of `make test`.
Init exercises the runtime in `userspace/tests/service_execution.cpp` under `SELF_TESTS`.
`SERVICE_DEMO=1` selects the reference demo at boot. Normal startup launches
the signed terminal, network and input services separately from device
drivers. See [service identity](../../docs/service-identity.md) for role
admission and [NIC drivers](../../docs/nic.md) for network device ownership.

`Config::transform_dependency` optionally forwards transforms through an exclusively
borrowed, connected client. The dispatcher owns eight bounded continuations while
workers remain available for local operations. Read [the dependency contract](../../docs/service-dependencies.md)
for declared paths, cancellation, uncertainty and teardown; do not call blocking
client waits from a service operation callback.

Construct a ledger only after authenticated setup succeeds. One private mutex
must serialize a budget and all its ledgers, including entry inspection. Retain
no returned entry pointer beyond that scope. The fixed entries themselves are
the job/completion ledger; scan queued entries to select work, rather than
maintaining a separately allocating queue. Workers may execute only after an
`ok` claim. An `ignored` deadline claim has selected an expired terminal result.
Connection/request identities must be validated by the decoder before passing
CANCEL/RELEASE keys to the ledger. A protocol error requires connection teardown.

### Ledger transitions

| Operation | Preconditions and effects |
| --- | --- |
| `prepare` | Reserve one request, two responses and bytes for input, output, metadata and both response headers. Hold these credits and backing references while validating and copying input outside the mutex. |
| `accept` / `reject_preparation` | Accept makes the slot claimable before ACK delivery. On rejection, clean up and roll back preparation, preserving the slot generation. |
| `acknowledge` / `deliver` | Record a successful ACK send before final delivery. A blocked send changes neither state nor credit. |
| `finish` / RELEASE | Finish after the worker's last buffer access. A matching RELEASE permits retirement once local users have quiesced. |
| `disconnect` / `discard` | Disconnect stops admissions and claims while retaining entries. After local cleanup, discard nonexecuting entries. Executing entries must finish first. |

Retiring accepted work advances its generation. Exhaustion closes the
connection. The budget must outlive its ledgers, and all entries must retire
before ledger destruction.

The budget is logical reserved capacity, not a measurement of malloc overhead,
kernel charges, or remote references. The runtime must provide the actual bounded
storage before acceptance and separately bound connection setup, fixed pool
allocations and rejection/control responses. Both response credits remain charged
until retirement, even after ACK delivery. Copies, allocations, IPC and resource
cleanup run outside the private mutex; the runtime must enforce local quiescence
before invoking retirement helpers. Bounded failure/retained-reference coverage is
listed below and indexed in the service execution contract; it does not establish
whole-kernel physical-memory accounting or arbitrary-interleaving exhaustiveness.

## Service runtime

`run_service` (`run_copied_service` is a compatibility wrapper) takes ownership of a nonblocking scoped seqpacket listener
and borrows a pollable shutdown descriptor. Readability or closure of that
descriptor requests shutdown. The launcher supplies an instance generation and
allowed client UID. The dispatcher checks SO_PEERCRED and owns every accepted
endpoint until close; workers never access those FDs. `connect_copied` checks the
service's creation PID and the client's effective UID, then performs bounded
HELLO/OFFER/READY setup. This helper establishes a session; it does not implement
request tokens. `connect_shared` adds mapped pools before READY; `ServiceClient`
owns either subsequent lifecycle (`CopiedClient` remains a source-compatible alias).

### Runtime capacity and scheduling

The runtime allocates one fixed server object containing four connection slots,
eight input/output pairs of at most 1024 bytes per connection, the ledgers and
one pending rejection per connection. Shared connections additionally reserve
two objects and one private input snapshot allocation during setup; see below.
It creates two workers by default (one is
also supported).

There are no per-request allocations. Request-budget charges
are additional logical admission limits; the fixed server allocation, pthread
stacks and kernel descriptor/transport storage exist independently of those
charges. Final statistics assert empty logical reservations, not exact physical
page accounting. Setup defaults to a two-second deadline. Established idle
connections have no polling timeout.

Each dispatcher pass rotates its starting connection and processes at most four
incoming and four outgoing records per connection plus four accepts. Worker
selection rotates connections and slots under the private mutex. Workers park
on a condition variable; accepted ledger entries are the work queue. A terminal
entry retains its immutable output until RELEASE. ACKs precede their corresponding
terminal records, and blocked sends leave both state and storage reserved.
Admission rejection occupies one fixed outbox entry and stops further reads on
that connection until sent.

Excess connections and malformed peers are closed.
Seqpacket POLLOUT only promises space for a small record. If the first send after
POLLOUT still returns EAGAIN, this sole-sender runtime closes that connection to
avoid spinning on an undersized writable window. A hostile early-RELEASE test
fills the byte queue and verifies this policy and draining terminal records before EOF.
An indefinitely non-reading peer may retain its bounded quota; there is no
established-connection eviction timer or CPU-share guarantee.

### Worker completion notifications

Workers publish terminal state under the mutex, unlock, then publish the private
`CompletionNotification`. Its default shared event owns one page/object charged
to ordinary shared-object quotas; its setup FD is closed after mapping. The
consumer captures the sequence before scanning the ledger, then waits on the
event together with listener/control/stop descriptors and absolute setup
deadlines. Brief waits use the existing qualified hardware helper before kernel
parking. Only trusted in-process workers access the event; no client receives it.

Set `Config::shared_completion_event=false` for the coalescing nonblocking pipe
backend. Drain/clear precedes the scan; EAGAIN on publish is already covered by
readiness. Both paths keep the completion ledger authoritative and join all
workers before releasing notification backing. Neither allows a live runtime
to be forked. Gate tests cover publication after scanning and before enrollment;
startup tests cover worker, descriptor and shared-object quota rollback.

Statistics include combined completion waits and event-ready returns. The
existing dispatcher hardware counters include qualified brief waits. Libc futex
park counters do not include native combined waits, and a combined-wait call need
not actually park when a descriptor/event is already ready.

Transform XORs each opaque input byte with 0x5a and requires sufficient output
capacity. Counter takes no input, needs eight output bytes, increments a serialized
service-local unsigned 64-bit counter (modulo 2^64), and returns it little-endian.
It has no durability/replay guarantee. Worker publication through the private
mutex and copied control transport is combined with explicit release/acquire
fences around shared input/output publication and consumption.

Shutdown closes admission/endpoints, retires nonexecuting entries, wakes and joins
workers, then releases all remaining local storage. Executing operations retain
their slot until their last access. Unexpected pthread/private-state failures
terminate the whole service process with status 125. Ordinary setup/allocation
failures unwind resources and return an errno value. No kernel or scheduler
interface changed.

### Execution profiles

Run `make -j2 test-service-execution` for the two-vCPU KVM profile, or set
`SERVICE_TEST_CPUS=1`. Tests include
setup timeout/wrong generation/unexpected SCM_RIGHTS, connection capacity+1,
four independent clients with 512 pipelined requests, exact credit restoration,
gated cancellation versus claim, expiry, full rejection and byte queues,
in-flight shutdown, and completion enrollment races. Test gates exist
only with SELF_TESTS.

The full userspace target also requires the service marker.
The suite also overlaps an eight-request busy client, a one-request sparse
client and unrelated runnable computation in both copied/shared modes. All must
progress within a bounded observation interval; shutdown checks exact operation
counts and empty credits. These functional checks are complemented by
[`benchmark-service`](../../docs/service-benchmark.md), with verified affinity,
backend qualification, isolated and mixed-load samples.

For architecture work, run AUTO, the hardware profile for the host and a
masked fallback regression separately. See the [AMD](../../docs/amd-validation.md)
and [Intel](../../docs/intel-validation.md) guides for host requirements.

```sh
make -j2 test-service-execution SERVICE_TEST_WAIT=waitpkg USER_TEST_CPU_PM=0
make -j2 test-service-execution SERVICE_TEST_WAIT=park USER_TEST_CPU_PM=0 USER_TEST_CPU=host,migratable=off,mwaitx=off,waitpkg=off
# On a supporting AMD host and compatible QEMU:
make -j2 test-service-execution SERVICE_TEST_WAIT=mwaitx USER_TEST_CPU_PM=1
```

`SERVICE_TEST_WAIT` accepts `auto` (default), `park`, `pause`, `waitpkg`, or
`mwaitx`. Hardware profiles require at least two CPUs, a qualified common TSC,
the kernel capability bit, and libc's successful CPL3 probe. The test selects the
mode before forking any participants, records worker/dispatcher thread-local
counters over service execution, and fails if workers made no hardware attempts
or if any PAUSE fallback occurred.

Startup probes are excluded from these counts.
The runner requires the named profile's success marker in addition to the complete
service suite, so unavailability is failure. Explicit modes exercise all libc
wait classes; AUTO's WAITPKG mutex/RW PAUSE policy remains unchanged. Mode selection
is restored to AUTO afterward. Counters are absent when both SELF_TESTS and
PERF_TESTS are zero.
Counts describe helper attempts, not retired-instruction counts or performance.

## Client ownership

`ServiceClient` owns one authenticated connection and eight fixed pending entries
with private copied output or read-only shared output. It does not allocate per request. One event-loop
owner serializes every call, including destruction; it may move ownership between
threads only while quiescent. Do not call from signal handlers or leave live users
of inherited/duplicated endpoints. `descriptor()` is borrowed for poll only.
A client object connects once; a new connection uses a fresh object and tokens.

- `submit` copies input into a bounded seqpacket or the selected shared input
  slot, then publishes its control record and returns a token containing
  instance, connection, request ID, slot and generation. Zero means a token exists,
  not that the service accepted it. EAGAIN/invalid input leaves the output token
  and slot ownership unchanged. Any other ambiguous send closes the connection
  and creates an UNKNOWN token; it is never retried automatically.
- `dispatch` drains a bounded reply batch for all pending requests. It requires
  matching identities, exactly one ACCEPTED before TERMINAL, and output
  within the submitted capacity and negotiated transport mode. Invalid replies close the connection. EOF is
  interpreted only after queued records are consumed. Known terminal/rejected
  results survive connection loss; unresolved requests become UNKNOWN.
- `wait` takes an absolute monotonic nanosecond deadline (zero means infinite).
  ETIMEDOUT/EINTR ends only that wait and preserves its token. Zero returns a
  terminal, rejected or unknown result; callers must inspect the state. Waiting
  for one token also correlates replies for other tokens. `inspect` does no I/O.
- `cancel` coalesces successful cancellation sends. It makes no promise that the
  worker has not started; only a CANCELLED terminal proves no effect. Nonblocking
  control EAGAIN leaves the token available for retry.
- `release` rejects nonfinal tokens. For a live terminal it sends RELEASE before
  making the slot reusable; transport order places the next SUBMIT afterward.
  Rejected tokens consume a request ID but retain their slot generation. Released
  tokens are invalid, including a second local release. Output pointers remain
  valid only until release/destruction. A control-send failure other than EAGAIN
  closes the connection but retains the final token for a subsequent local release.
- `abandon` explicitly closes without draining and marks unresolved requests
  UNKNOWN; already known finals survive. Destruction closes the owned endpoint.
  There is no reconnect, replay, background receiver or concurrent-caller API.

Guest tests hold both workers to check timeout/EINTR, cancellation, start expiry,
capacity, late collection and ordered generation reuse. Further tests kill a
service after counter commit but before its terminal publication, drain a different
queued terminal through EOF, and restart under the same scope/name with a fresh
generation. Killing before the ACCEPTED record arrives also produces UNKNOWN.
A synthetic peer checks terminal-before-ACK, foreign instance, stale generation,
oversized output and duplicate ACK rejection. Client death in every phase and exact whole-system resource accounting still
require separate qualification.


## Shared pools and leases

`ServiceClient::connect_shared` selects shared mode (up to 65536 bytes per slot).
`connect` retains copied mode (up to 1024 bytes). Both use the same bounded
request table, control protocol, cancellation, release and unknown-outcome rules.
No mutex or request metadata lives in peer-writable shared memory.

Shared setup creates two fresh anonymous fixed-size objects per connection.
Slot stride is `round_up(payload_bytes, 4096)` and object size is `slots * stride`,
with one to eight slots. Input and output objects are distinct. The service maps
input read-only and output writable before attenuating its transferable handles.
It adds SEAL_SEAL (not SEAL_WRITE) to prevent further sealing.

OFFER carries
exactly two descriptors in input/output order: input has MAP_READ, MAP_WRITE,
STAT and TRANSFER; output has MAP_READ, STAT and TRANSFER. There is no delegated
SEAL, ordinary WRITE/resize, or execute authority. TRANSFER permits onward
delegation of those same rights; neither exit nor local cleanup revokes aliases.
The authenticated service is responsible for creating the fixed anonymous backing.

The receiver uses MSG_CMSG_CLOEXEC, validates mode/identity/geometry, exact descriptor
count and rights, shared-object seals and exact size, distinct object identities,
and both mappings before READY. Truncation and every installed unexpected handle
are cleaned up. HELLO, READY and post-READY records accept no handles. The client
maps input writable and output read-only; mmap/mprotect cannot regain output write
rights. The existing object/mapping quotas remain authoritative.

At setup the server also allocates `slots * payload_bytes` of private input scratch.
Before accepting SUBMIT, it snapshots the validated input range there. Subsequent
client mutation cannot alter that accepted snapshot; mutation during the copy can
produce mixed opaque bytes and is not an immutability guarantee. Workers write
only their output slot. Release/acquire fences surround control publication and
consumption; the private worker mutex also orders worker/dispatcher handoff.
Shared SUBMIT/TERMINAL contain only the 80-byte header, with inline flag/length
zero. No peer-supplied byte offset is used.

The four setup/connection slots bound pool storage even before request admission:
at maximum geometry each connection owns 1 MiB of shared objects and 512 KiB of
private snapshots, plus the existing fixed server storage. The default aggregate
request budget is 32 requests, 8 MiB of logical byte reservations and 64 response
credits. These are admission limits, not exact physical allocation measurements.
There are no per-request pool allocations. Disconnected ledgers retain executing
entries until their last access; mappings/snapshots are reclaimed outside the
private mutex after the ledger retires, and all workers join before final teardown.
Client mappings remain owned by the client object until destruction, including
known results after EOF. Explicit raw `SharedPool` users must quiesce local accesses
before reset. Remote mappings and descriptors remain separately charged owners.

Guest coverage repeats client timeout/EINTR/cancel/expiry and kill/restart tests
in shared mode. Four independent clients pipeline 64-KiB transforms through all
eight slots. Tests check real output write faults, post-accept input mutation,
partial object-creation rollback, incomplete READY expiry, malformed handle count/
rights/size/identity and truncated offers.

Client death is gated while two workers
execute and a third request is queued: queued work is retired, workers retain
both objects until quiescence, and exact object quota returns afterward. Retained
old mappings remain charged after service exit and cannot affect fresh connection
objects; dropping the final references restores the original object quota. This
is object-accounting evidence, not a whole-kernel physical-page leak proof.


## Selectable production demo

`/bin/service-demo [copied|shared|both]` is an embedded static PIE; the default is
both modes. It starts a confined frontend and leaf with two workers each and one
child client per selected mode. Each client pipelines sixteen transforms through
eight slots, then submits a frontend-local counter. The frontend uses bounded
asynchronous continuations over a shared-payload connection to the leaf. Client
payloads are 1 KiB copied or 64 KiB shared. The supervisor checks child statuses,
stops and joins the frontend before the leaf, and verifies both services' operation
counts and empty logical credits. Clients receive no leaf capability. This is a
functional demonstration, not a benchmark.

```sh
# In the native shell:
/bin/service-demo
/bin/service-demo copied
/bin/service-demo shared
# Select at boot, then continue to the usual shell/keyboard program:
make run SERVICE_DEMO=1 SELF_TESTS=0 SCHED_DEBUG=0 QEMU_CPUS=2
# Bounded production checks through BIOS and OVMF:
make -j2 test-service-demo
make -j2 test-service-demo-uefi
make -j2 test-service-demo USER_TEST_CPU_PM=0 USER_TEST_CPU=host,migratable=off,mwaitx=off,waitpkg=off
```

`SERVICE_DEMO` defaults to zero and does not change shell selection. Init checks
and reaps the demo before starting its usual interactive child. The executable
always exists in the embedded namespace, so it can also be launched manually
from the shell (under /recovery on a disk root). It closes inherited
nonstandard FDs with `close_range` before creating its
scope.

Server setup closes unneeded pipe/scope/stdin handles, attenuates diagnostic
FDs to existing WRITE/STAT rights, drops device rights and enters capability mode.
Clients close inherited supervisor stop/report handles, so they cannot prevent
shutdown EOF. Supervisor failure cleanup closes shutdown, kills/reaps remaining
clients and reaps the service. Each invocation uses a fresh scope with one instance;
there is no restart or uncertain replay in the demo.

Production targets force SELF_TESTS=0, SCHED_DEBUG=0 and PERF_TESTS=0. Test gates,
wait override APIs and wait counters are absent; libc uses AUTO. These boots
establish production execution, not explicit hardware-wait attempt coverage. Use
the instrumented `test-service-execution SERVICE_TEST_WAIT=waitpkg` (or supported
MWAITX profile) alongside them.

The regression additionally covers an inherited control endpoint after its original
process exits. A descendant submits another request on that same connection; only
the descendant's subsequent close/exit produces EOF. Executing workers still retain
both pool objects, queued work retires without execution, and the final object
quota returns after workers finish. This tests endpoint ownership, not automatic
process-death notification or remote-map revocation.


## Diagnostic coverage and measurements

Pool setup injection exists only under SELF_TESTS. Eight creation/seal/map/rights
steps and two receiver map steps exercise rollback against real descriptor and
shared-object quotas. A dispatcher snapshot-allocation failure leaves copied
clients usable. With the pipe backend selected, a held-dispatcher gate fills the
real notification pipe and checks that EAGAIN coalesces a wake without losing the
ledger completion.

PERF_TESTS adds thread-local wait counters, aggregated worker/dispatcher scheduled
guest time, and owner-local transport send/receive/poll attempts and transferred
record bytes. Client transport counters begin after READY; dispatcher counters
include handshake records. These fields and setup fault hooks are absent from
ordinary production. `make -j2 benchmark-service` uses the production runtime with
SELF_TESTS=0, with independently validated evidence parsing and verified affinity.
See [measurement scope and results](../../docs/service-benchmark.md).
