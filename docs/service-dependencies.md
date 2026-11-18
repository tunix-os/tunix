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

## Opt-in phase timing

`make -j32 test-service-demo SERVICE_DEMO_PERF=1` enables PERF_TESTS in the otherwise
non-self-test demo. Each continuation timestamps successful local submission
return and the dispatcher's first observation of a known final result. Aggregate
count, sum and maximum report that interval separately from observation-to-local
retirement (output copying and downstream RELEASE, including release backpressure).
Unknown outcomes and teardown without an observed result are censored. A known
result retained through shutdown still contributes its actual retirement interval.
The demo checks sample accounting and prints a `dependency timing` record.

A separate `dependency queue` record measures acceptance-to-final-submission-start
and the duration of that publication call. Acceptance timestamps occupy fixed
per-slot storage and are overwritten only on a new accepted slot incarnation.
Definitive unpublished retries retain the original acceptance timestamp; their
attempts/delays remain in queue residence and do not add samples. Queue/publication
counts cover tokens created by submit, including tokens subsequently becoming
UNKNOWN. Cancellation, expiry and rejection before submission have no such sample.
Thus their denominator may exceed the known-result timing denominator.

These are bounded diagnostic totals over the whole demo, with clock-read overhead.
They include provider queueing, execution, transport and dispatcher scheduling;
they cannot isolate those costs. Frontend queue residence and publication are
reported separately and are not CPU-time measurements. Storage is fixed per slot
and continuation; no per-request allocation is added.
The default SERVICE_DEMO_PERF=0 retains uninstrumented production execution.
The warmed placement results below remain workload-specific; per-request causal
analysis is still needed before changing scheduler handoff policy.

## Pinned screening runner

On the 9950X, run sequentially without concurrent builds or stress:

```sh
make -j32 benchmark-dependency SERVICE_BENCH_REQUIRE_BACKEND=mwaitx USER_TEST_CPU_PM=1 \
  SERVICE_BENCH_HELPER_CPUS=0,8,16,24 DEPENDENCY_BENCH_OUTPUT=build/dependency-screen/new-run
```

The existing service benchmark runner's `--dependency` mode records source/diff,
image and QEMU identities, raw serial and affinity verification. It requires two
guest CPUs, qualified common TSC/CPL3 capability, actual worker hardware attempts
in both services, no worker/dispatcher PAUSE fallback, exactly one record for each
phase and complete configured sample accounting (32 short or 256 warmed). Parser tests reject missing or
duplicate records, bad timing bounds and unqualified execution. Timing-enabled
demos publish a placement checkpoint before launching the services.

The default AUTO whole-chain workload has no warmup, two concurrent clients
and mixed payload sizes; DEPENDENCY_WARM=1 selects the longer workload below.
It supplies phase totals/maxima and aggregate lifetime wake timing, not percentiles,
steady-state throughput, isolated payload comparisons or per-request causal wake
latency. Client helper counters are not collected here; hardware execution gates
apply to the two services. Repeated runs are required to examine variation, and
pinning does not isolate the machine from other host work.

AUTO qualification currently requires a single usable wait backend matching the
requested backend; dual-usable configurations are refused rather than inferring
which instructions ran from an undifferentiated attempt counter. The two initial
9950X runs are retained under `build/dependency-screen/run-{1,2}` with verified
same-LLC placement and zero service pauses. Their differing phase totals illustrate
why this screening workload alone cannot justify handoff or donation policy.

## Placement matrix

Build the instrumented image first, then run the matrix without concurrent builds
or stress. The following CPU numbers apply only to the verified 9950X topology:

```sh
python3 tools/dependency_matrix.py --disk build/service-demo/images/tunix.img \
  --output build/dependency-placement-new \
  --placement same-llc:1,2 --placement split-llc:1,9 --placement smt:1,17 \
  --helper-cpus 0,8,16,24 --require-backend mwaitx --cpu-pm
```

The runner defaults to three rounds, rotates placement order and runs VMs strictly
sequentially. It requires a fresh output directory, records host topology, and
checks every run's image hash and verified affinity. A failed child retains its
logs and prevents summary publication. The summary reports the median and range
of per-run means for each phase; these are **not request latency percentiles**.
All underlying qualified results and raw serial remain available. Select explicit
placements from the current host topology; the labels themselves do not validate
LLC/SMT relationships. N100 has no SMT or separate LLC placement to compare.

Initial three-round 9950X screening (`build/dependency-placement-1`) passed all
nine hardware/affinity gates with one unchanged image. Median of per-run means,
in microseconds:

| Placement | Frontend queue | Publication | Result wait | Retirement |
| --- | ---: | ---: | ---: | ---: |
| Separate cores, same LLC | 141.13 | 22.56 | 389.21 | 24.47 |
| Separate LLCs | 185.02 | 26.14 | 450.76 | 23.86 |
| SMT siblings | 206.80 | 25.76 | 590.52 | 27.19 |

These intervals overlap across requests and must not be summed into throughput.
Result wait includes provider work, transport and scheduling. The observed ordering
is a reason to retain placement controls in further experiments, not evidence
that a particular scheduler policy caused the difference. Per-phase distributions and per-request causal wake attribution remain follow-on work. Aggregate
scheduler wake attribution is now available as described below.

## Scheduler wake attribution

PERF_TESTS adds current-thread `TU_ARCH_WAKE_STATS` (0x5105, version 1, 64 bytes).
The existing jump operation remains 0x5104; existing thread-stat layouts are
unchanged. Production builds return ENOTSUP. Snapshots use the current-thread
interrupt guard and copy to userspace after the snapshot, retaining EFAULT on bad
output addresses.

The timestamp begins at the first sleeping-thread notification in `wake_locked`,
including wake-before-park-completes. It ends at that thread's next dispatch before
context restoration. This includes old-stack retirement and scheduler dispatch
preparation, but excludes blocked time before notification and userspace resume
work afterward. Affinity requeues preserve the pending timestamp. Initial starts
and preemption/yield requeues contribute only to the existing runnable counters;
they are not labelled wakes. The counters do not change queue admission, EEVDF
debt, affinity or CPU accounting. Timing state is absent outside PERF_TESTS.

The instrumented chain prints four `dependency-wake` records: frontend worker
aggregate, frontend dispatcher, leaf worker aggregate, leaf dispatcher (IDs 0–3).
These are whole-thread-lifetime snapshots; dispatcher startup can be included.
They are not per-request causal traces, and timer/signal wakes are included.
The runner rejects missing/duplicate participants and inconsistent counts/totals;
the guest rejects clock regressions. A real timer-backed sleep and bad copyout
qualify the native query in the instrumented demo. Kernel timers/IRQs and host
vCPU scheduling can affect these intervals, so they are guest wall-clock latency,
not host execution time.


## Warmed placement screening

`make benchmark-dependency DEPENDENCY_WARM=1` retains the same two-client,
8-slot pipeline but executes 32 warmup transforms followed by 128 measured
transforms per client. Warmup requests still execute the full protocol and credit
retirement; only their phase timing samples are excluded. Each phase has 256
measured samples. Whole-thread wake snapshots intentionally include warmup.
The default remains the short 16-transform-per-client functional workload.

Three rotating warmed rounds on the 9950X passed all nine affinity and hardware
qualification gates (`build/dependency-placement-final`, confirming the earlier warmed matrix).
Median run means in us:

| Placement | Frontend queue | Publication | Result wait | Retirement |
| --- | ---: | ---: | ---: | ---: |
| Same LLC | 130.65 | 15.48 | 225.77 | 13.56 |
| Split LLC | 138.51 | 18.36 | 246.18 | 14.18 |
| SMT siblings | 141.99 | 16.89 | 310.26 | 15.14 |

These are mixed-payload whole-chain samples, not isolated transport benchmarks
or percentiles. They support retaining placement controls, but do not establish
that scheduler donation or handoff would improve the workload. EEVDF admission,
virtual deadlines and accounting remain unchanged. Per-request causal wake traces
and payload-isolated experiments remain optional performance investigations.

The warmed dependency fixture records a leaf worker's last wake interval
overlapping each request's admission-to-claim interval. It counts arrivals
with all local workers already executing prior claims. The totals include the
leaf's warmup; frontend phase totals exclude warmup. Set
`DEPENDENCY_COMPETITORS=6` on `benchmark-dependency` to run the chain beside
six ordinary CPU-bound processes with scheduler-managed placement.
`DEPENDENCY_REQUEST_NS` optionally sets the existing CPU-local scheduler sysctl
from the benchmark launcher before either service is admitted. See
[interactive scheduling](scheduler-interactive.md) for interpretation.
