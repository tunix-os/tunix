# Bounded asynchronous service dependencies

The reference runtime supports one explicitly configured downstream transform
service. `Config::transform_dependency` exclusively borrows an already connected,
idle `ServiceClient`; the caller must keep it alive until `run_service` returns.
It cannot also select the synchronous `transform` callback. Ordinary clients and
libc wrappers keep their synchronous interfaces; the service's internal operation
uses dispatcher-owned continuations instead of parking a worker on another service.

## Composition and authority

`Config::dependency_path` records the known chain as up to eight `(PID, instance)`
nodes, starting with this service and its immediate provider, ending at the leaf.
Each configured runtime receives its own suffix. Admission validates the local
process/instance, the client's authenticated immediate peer and distinct positive
PIDs/nonzero instance IDs. A repeated process is rejected even with a different
instance ID. Compose and connect services from leaf toward caller before serving
requests. Startup validation failure retires the owned listener and leaves the
unused borrowed client intact. Once runtime startup proceeds, teardown abandons
that connection; reconnect requires a fresh client and explicit composition.

This is trusted launcher configuration, not authority or distributed cycle
proof. A declared tail is not independently attested by the peer; the composing
launcher is responsible for its accuracy. Existing scoped connection handles and
peer-credential/instance validation grant access. A path cannot grant endpoints,
raise scheduling priority or discover undeclared callback/wait cycles. Arbitrary
callbacks must not reenter the runtime or synchronously depend back on callers.
Dynamic graphs, multiple downstream edges and general deadlock detection are not
implemented. No graph lookup or kernel registry is added to request dispatch.

## Execution and ownership

The server prepays eight continuation records, independent of its local workers,
normal ledger entries and the two response credits reserved for each accepted
request. No per-request allocation occurs. Only the dispatcher accesses the
borrowed client. Workers skip dependent transforms and remain available for local
operations. Full downstream slots leave additional upstream requests queued;
control, cancellation and completion processing keep their own bounded capacity.

Each pass drains bounded downstream replies, retires completed continuations and
scans at most 32 queued entries with a rotating start. Claim occurs before any
submission. The existing client copies input into its own copied/shared payload
storage; the continuation retains the exact upstream connection/key and downstream
token. The executing upstream ledger pins its snapshot and output until the
result has been copied and the downstream lease released. A connection cannot
be reused while one of these owners remains. All downstream operations run
outside the ledger mutex and use nonblocking transport calls.

A definitive unpublished `EAGAIN` may requeue a claim with the same identity and
credits. `Ledger::requeue_unstarted` is valid only for the sole owner before any
effect or ambiguous publication. Slot exhaustion waits for replies; transport
pressure enables POLLOUT. If a record still cannot fit after writable readiness,
the connection is abandoned rather than busy-spun, matching the runtime's existing
bounded transport policy. Pending RELEASE retains its token and copied output;
a known final stays known if the release transport then fails.

The downstream descriptor joins completion/listener/client/stop/deadline waiting.
No worker waits on the provider, no idle timer scans pending requests, and no
arbitrary callback runs from a hardware interrupt. A local abandonment that makes
previously scanned entries UNKNOWN requests one immediate reinspection. This
bounded ready work does not change scheduler eligibility, debt or accounting.

## Cancellation, uncertainty and retirement

Queued upstream requests remain cancellable without effects. Once submitted,
cancellation does not undo execution; ordinary wait timeouts retain tokens and
leases. Start deadlines retain their absolute value when forwarded. A known
successful provider result is copied before RELEASE and published once. Provider
rejection/failure/expiry maps to FAILED, which promises no rollback; only unclaimed
upstream requests can become CANCELLED/EXPIRED.

An ambiguous downstream operation closes the affected upstream connection so
unresolved caller tokens become UNKNOWN. The runtime never fabricates a no-effect
result or automatically replays a request. An already delivered result stays
known. A known downstream result that cannot reach a closed upstream connection
may still be unknown to that caller; connection-wide loss is deliberately
conservative. Unsubmitted work against a lost provider can fail locally without
creating a replacement connection.

On shutdown, upstream endpoints close first. The runtime abandons its downstream
connection, releases local tokens and retires continuations, then joins local
workers before freeing backing. This does not cancel remote execution or revoke
remote mappings. The provider must retain its own backing until its users
quiesce. A connected but permanently stalled provider can retain bounded request
credits until explicit shutdown; local work/control still progresses.

## Validation and limits

Host state tests cover path bounds/cycles/identity mismatch and unpublished
requeue credit/cancellation/disconnect rules. Live service-execution fixtures
reject an incorrect provider incarnation without consuming the borrowed client.
Copied and shared chains hold all eight continuations while both leaf workers
are stopped, complete an independent local counter, cancel queued overflow,
retain a timed-out executing request, then exercise normal completion, provider
SIGKILL and frontend shutdown before provider release. They check final logical
credits and restoration of shared-object quota after both processes retire. New
unsubmitted work after provider loss fails without reconnecting.

The production `/bin/service-demo` runs a confined frontend/leaf chain, forwarding
32 transforms with both client modes selected while keeping counters local.
`test-service-demo` and its UEFI variant require the chain marker with SELF_TESTS,
SCHED_DEBUG and PERF_TESTS disabled. Each service has two workers; leaf endpoint
authority stays private to the frontend and supervisor.
Both targets use `SERVICE_TEST_MEMORY` (512 MiB by default): the older 128 MiB
UEFI demo profile ran out of GRUB loading space before kernel entry. This is
firmware/embedded-image headroom, not a measured runtime memory requirement.

`dependency_submitted`, `dependency_unknown` and `peak_dependencies` are functional
ownership counters. Existing hardware-attempt counters qualify the selected wait
backend. They are not dependency-latency or scheduler-handoff measurements. The
reference pipeline does not yet provide arbitrary operation/fan-out adapters or
new cross-provider shared control rings; copied control retains its existing
wire format and separately attenuated payload mappings.
