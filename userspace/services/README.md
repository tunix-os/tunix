# Userspace service components

The kernel remains mostly monolithic. The first hybrid milestone follows the
[service execution contract](../../docs/service-execution.md).

`reference/protocol.{hpp,cpp}` and `reference/state.{hpp,cpp}` implement private,
versioned post-READY records and a bounded request ledger. They are reusable
freestanding code, tested directly by `make test-service-state` (also in `make test`).
That target runs ASan/UBSan host tests and compiles the same helpers with native
userspace flags. `reference/runtime.{hpp,cpp}` now supplies the copied-mode
dispatcher, fixed worker pool and authenticated setup. Init's SELF_TESTS sequence
exercises it through `tests/service_execution.cpp`; normal production startup
does not launch a service. `reference/client.{hpp,cpp}` supplies bounded pending
request tokens over copied mode. Shared payloads remain future work.

Construct a ledger only after authenticated setup succeeds. One private mutex
must serialize a budget and all its ledgers, including entry inspection. Retain
no returned entry pointer beyond that scope. The fixed entries themselves are
the job/completion ledger; scan queued entries to select work, rather than
maintaining a separately allocating queue. Workers may execute only after an
`ok` claim. An `ignored` deadline claim has selected an expired terminal result.
Connection/request identities must be validated by the decoder before passing
CANCEL/RELEASE keys to the ledger. A protocol error requires connection teardown.

`prepare` reserves one request, two response records, and bounded byte capacity
for input, output, ledger metadata and both response headers. Validate/copy input
outside the mutex while keeping those reservations and backing references alive;
then `accept`, or clean up and `reject_preparation`. Acceptance makes the entry
claimable without waiting for ACK delivery. After successful transport sends,
`acknowledge` and `deliver` record ACK/final delivery in that order. A blocked
send changes neither state nor credit. `finish` requires the worker's last buffer
access to have completed. Matching RELEASE permits cleanup and retirement; it
does not authorize freeing storage still used by a local caller.

`disconnect` stops admissions/claims but releases nothing. After local cleanup,
`discard` retires nonexecuting entries. Executing entries must finish first.
Preparation rollback preserves the slot generation; retiring accepted work
advances it. Exhausting a generation closes the connection rather than wrapping.
No destructor silently frees live reservations: the owner must retire all entries
before destroying a ledger, and the budget must outlive its ledgers.

The budget is logical reserved capacity, not a measurement of malloc overhead,
kernel charges, or remote references. The runtime must provide the actual bounded
storage before acceptance and separately bound connection setup, fixed pool
allocations and rejection/control responses. Both response credits remain charged
until retirement, even after ACK delivery. Copies, allocations, IPC and resource
cleanup run outside the private mutex; the runtime must enforce local quiescence
before invoking retirement helpers. Shared-payload ordering and the full
failure/retained-reference matrix remain future work.

## Copied runtime

`run_copied_service` takes ownership of a nonblocking scoped seqpacket listener
and borrows a pollable shutdown descriptor. Readability or closure of that
descriptor requests shutdown. The launcher supplies an instance generation and
allowed client UID. The dispatcher checks SO_PEERCRED and owns every accepted
endpoint until close; workers never access those FDs. `connect_copied` checks the
service's creation PID and the client's effective UID, then performs bounded
HELLO/OFFER/READY setup. This helper establishes a session; it does not implement
request tokens. The `CopiedClient` wrapper below owns the subsequent lifecycle.

The runtime allocates one fixed server object containing four connection slots,
eight input/output pairs of at most 1024 bytes per connection, the ledgers and
one pending rejection per connection. It creates two workers by default (one is
also supported). There are no per-request allocations. Request-budget charges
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
that connection until sent. Excess connections and malformed peers are closed.
Seqpacket POLLOUT only promises space for a small record. If the first send after
POLLOUT still returns EAGAIN, this sole-sender runtime closes that connection to
avoid spinning on an undersized writable window. A hostile early-RELEASE test
fills the byte queue and verifies this policy and draining terminal records before EOF.
An indefinitely non-reading peer may retain its bounded quota; there is no
established-connection eviction timer or CPU-share guarantee.

Workers publish terminal state under the mutex, unlock, then write one byte to a
private nonblocking pipe. EAGAIN means an existing readable notification covers
the next scan. The dispatcher drains up to 256 bytes before checking ledger state
and constructing its next poll set. It watches POLLOUT only when an outbox has
pending work. The completion ledger remains authoritative; no separate allocating
completion queue exists. A gate test covers publication after notification drain
and after the readiness snapshot but before poll enrollment.

Transform XORs each opaque input byte with 0x5a and requires sufficient output
capacity. Counter takes no input, needs eight output bytes, increments a serialized
service-local unsigned 64-bit counter (modulo 2^64), and returns it little-endian.
It has no durability/replay guarantee. Worker publication through the private
mutex and copied transport suffices here; shared-memory ordering is separate work.

Shutdown closes admission/endpoints, retires nonexecuting entries, wakes and joins
workers, then releases all remaining local storage. Executing operations retain
their slot until their last access. Unexpected pthread/private-state failures
terminate the whole service process with status 125. Ordinary setup/allocation
failures unwind resources and return an errno value. No kernel or scheduler
interface changed.

Run `make -j2 test-service-execution` for the two-vCPU KVM profile, or set
`SERVICE_TEST_CPUS=1 USER_TEST_CPU=host,migratable=off,waitpkg=off`. Tests include
setup timeout/wrong generation/unexpected SCM_RIGHTS, connection capacity+1,
four independent clients with 512 pipelined requests, exact credit restoration,
gated cancellation versus claim, expiry, full rejection and byte queues,
in-flight shutdown, and completion enrollment races. Test gates exist
only with SELF_TESTS. The full userspace target also requires the service marker.
These are functional checks; benchmark and shared-buffer profiles remain pending.

For ongoing architecture work, require an explicit hardware-wait profile as well:

```sh
make -j2 test-service-execution SERVICE_TEST_WAIT=waitpkg
make -j2 test-service-execution SERVICE_TEST_WAIT=park USER_TEST_CPU=host,migratable=off,waitpkg=off
# On a supporting AMD host and compatible QEMU:
make -j2 test-service-execution SERVICE_TEST_WAIT=mwaitx USER_TEST_CPU_PM=1
```

`SERVICE_TEST_WAIT` accepts `auto` (default), `park`, `pause`, `waitpkg`, or
`mwaitx`. Hardware profiles require at least two CPUs, a qualified common TSC,
the kernel capability bit, and libc's successful CPL3 probe. The test selects the
mode before forking any participants, records worker/dispatcher thread-local
counters over service execution, and fails if workers made no hardware attempts
or if any PAUSE fallback occurred. Startup probes are excluded from these counts.
The runner requires the named profile's success marker in addition to the complete
service suite, so unavailability is failure. Explicit modes exercise all libc
wait classes; AUTO's WAITPKG mutex/RW PAUSE policy remains unchanged. Mode selection
is restored to AUTO afterward, and these counters are absent with SELF_TESTS=0.
Counts describe helper attempts, not retired-instruction counts or performance.

## Copied client ownership

`CopiedClient` owns one authenticated connection and eight fixed pending entries
with private output storage. It does not allocate per request. One event-loop
owner serializes every call, including destruction; it may move ownership between
threads only while quiescent. Do not call from signal handlers or leave live users
of inherited/duplicated endpoints. `descriptor()` is borrowed for poll only.
A client object connects once; a new connection uses a fresh object and tokens.

- `submit` copies input into one bounded seqpacket and returns a token containing
  instance, connection, request ID, slot and generation. Zero means a token exists,
  not that the service accepted it. EAGAIN/invalid input leaves the output token
  and slot ownership unchanged. Any other ambiguous send closes the connection
  and creates an UNKNOWN token; it is never retried automatically.
- `dispatch` drains a bounded reply batch for all pending requests. It requires
  matching identities, exactly one ACCEPTED before TERMINAL, and copied output
  within the submitted capacity. Invalid replies close the connection. EOF is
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
oversized output and duplicate ACK rejection. Shared pools, client death in every
phase, inherited endpoint retention and exact whole-system resource accounting
still require separate qualification.
