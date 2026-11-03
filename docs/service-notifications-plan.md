# Service notifications, dependencies and optional adapter lifetime

Approved direction (2026-11-03): include hardware-assisted notification in the
initial design, retain the current signed-launch/capability trust model, and
extend existing readiness, synchronization and loader mechanisms. The completed
dispatch audit is in [service-authority-audit.md](service-authority-audit.md).
Networking, automatic service code injection and continuous code sealing are
outside scope. This document tracks remaining work, not implemented guarantees.

## Notification contract

Queues contain requests; notifications only prompt inspection. Notifications may
coalesce or arrive spuriously. Publish data before notification; arm/recheck before
sleeping. Notification authority derives from existing descriptors and scoped
capabilities, never a caller-selected PID/APIC destination. Poll-compatible kernel
readiness must compose shared-queue work with control/retirement and deadlines.
Inherited endpoint references can prolong EOF; endpoint closure is not an oracle
for process death. Controlled bindings retain exact role incarnation semantics.

Start with existing nonblocking CLOEXEC notification pipes as the parked backend,
factoring shared mechanics and proving coalescing before extending shared-memory
enrollment. Reuse existing transport quota and FD rights; no second authority or
quota registry. Retire producers before destroying notification storage/FDs.

Hardware is included from the start in the backend contract:

| Receiver state | Delivery |
| --- | --- |
| Processing queues | Publish shared state and coalesce redundant notifications |
| Briefly idle on a CPU | Qualified MONITORX/MWAITX or UMONITOR/UMWAIT on aggregate event state |
| Running other work | Optional UINTR marks pending work; runtime handles it at safe points |
| Kernel parked/descheduled | Kernel readiness/wakeup and normal scheduler admission |

Preserve monitor/recheck/bounded-wait, common-TSC/CPL3 qualification and masked
fallback. Hardware waits do not release scheduler ownership or order memory.
No CPU-model assumption or forced CPUID bit enables an unsupported instruction.
The current 9950X directly reports MWAITX=1, UINTR=0. UINTR is optional, not part
of the Zen 3/Tiger Lake baseline; native qualification needs capable hardware.

UINTR enrollment must own supervisor tables and receiver state through migration,
fork/exec, revocation and teardown, preserving CET/KPTI/xstate. Initial handlers
only record pending work: no ordinary locks, allocation, arbitrary callbacks or
recursive libc. Bound/coalesce delivery and provide revocation for abusive peers.
An interrupt does not schedule a blocked thread or resolve dependency cycles.
The backend must preserve the same event/lifetime contract as kernel delivery.
See [Intel's architecture overview](https://www.intel.com/content/www/us/en/support/articles/000102531.html)
and [prototype integration notes](https://github.com/intel/uintr-linux-kernel/wiki/Setting-up-User-Interrupts);
the latter describe an older prototype, not current Linux availability guarantees.

## Implementation sequence

1. Factor bounded notification publication/drain machinery into a reusable
   component and migrate the reference service. Qualify full pipes, concurrent
   producers, publication around drain/arming, setup rollback and shutdown.
2. Add aggregate event enrollment and combined waiting, reusing poll and explicit
   shared-object identity/lifetime. Integrate qualified hardware brief waits,
   then park on work/control/deadline sources without periodic idle scans. Keep
   producer/consumer roles explicit and test missed-wakeup windows and aliases.
3. Extend the service runtime with bounded asynchronous dependent requests and
   continuations. Retain synchronous libc wrappers. Reserve completion/control
   capacity; never consume every worker waiting on another service. Begin with
   acyclic synchronous dependencies; review callbacks and record known wait chains.
   Cancellation/timeout never permits replay of an unknown accepted operation.
4. Measure queue, dependency and wake-to-run latency separately. Explore bounded
   scheduler handoff only with EEVDF eligibility/debt, affinity and CPU accounting
   preserved. Execution-budget donation is a separate policy step, not free CPU
   time or a substitute for cycle prevention. Do not add a global graph on every
   shared-memory request or promise detection of arbitrary application deadlocks.
5. Implement/qualify the optional UINTR backend on capable hardware. Keep backend
   selection independent of wire format; preserve the parked path. No performance
   claim without pinned comparisons against shared-store and kernel notification.

## Optional adapter code lifetime

This can proceed independently after the notification foundation. Explicitly
loaded native libraries register a versioned adapter; services cannot install
callbacks. Static applications retain built-ins; active role loader refusal stays.
Registration owns a loader module/dependency pin. Stable libc-owned registration
records and nonrecycled identities protect cached dispatch; atomic call admission
checks active state while acquiring the call reference. No loader lock on hot I/O.

Retirement stops new admissions, drains accepted work, removes callbacks and
releases direct bindings before dropping code pins outside registry locks. Add a
process-bound release operation to the existing binding API if needed; unloading
must not close application FDs. Uncertain cleanup returns incomplete/busy and
retains pins instead of unmapping executable code. Final dlclose cannot override
registration ownership. Fork (including raw fork), shared VM, exec and signal
reentry require explicit handling before enabling loadable dispatch generally.

Qualify one small test adapter first: concurrent unregister/calls, callbacks,
pending read ACKs, failed copyout, stale identities, provider death, actual code
unmapping and fresh reload. Existing arbitrary dlsym pointer quiescence remains
the application's responsibility.

## Validation and progress

Run focused host policy/concurrency tests, production service demo and live
service-execution profiles sequentially: required MWAITX on 9950X or WAITPKG on
N100, AUTO, and masked fallback. Retain common-TSC/actual-attempt evidence. Run
loader/dispatch tests when their code changes. Use 32 build threads on the 9950X,
but retain `-j2` for service-execution targets. Performance VMs stay sequential
and isolated from builds. Record completed slices here without duplicating their
contracts or leaving completed work described as pending.

Step 1 is complete: the reference service's pipe backend uses a reusable
process-private notifier. An atomic pending latch coalesces publications;
drain/clear precedes every covered-queue scan. ASan/UBSan host tests cover burst
coalescing, saturation and concurrent publication against poll enrollment. Live
required-MWAITX/AUTO/masked execution and the production demo passed; original
evidence is under `build/notification-*.log`.

Step 2's native [shared events](service-events.md) combine an owning shared
futex-key subscription, ordinary poll descriptors and an absolute deadline. The
cooperative helper integrates qualified hardware waits and arm/recheck without
a separate endpoint/authority registry. Full host, BIOS userspace, required/AUTO/
masked execution, required-MWAITX UEFI and production demo passed. The standalone
combined-wait fixture recorded 1036 hardware attempts and zero pauses in required
runs; masked AUTO recorded zero hardware attempts (`build/event-*.log`).

The reference dispatcher now defaults to a private shared completion event for
its own workers, with an explicit coalescing-pipe configuration retained. It
waits on event/listener/client/stop/deadline together. Clients retain separately
authorized copied control; they never access the aggregate. The one shared page
uses existing object quotas and survives until worker quiescence. Both backends
have deterministic enrollment races and real startup-resource failure coverage.
This is internal completion-queue integration, not a new cross-trust ring protocol.

Runtime integration passed the full host suite, BIOS userspace,
required-MWAITX/AUTO/masked BIOS service execution, required-MWAITX UEFI service
launch, the production demo and
AMD-Vi device-userspace execution. UEFI recorded 581 combined waits, 66 event-ready
returns and 2496 dispatcher hardware-helper attempts with zero PAUSE fallback.
Masked AUTO recorded zero hardware attempts in both workers and dispatcher.
These counters establish execution, not latency or time actually parked. Evidence
is under `build/completion-*.log`.

Step 3 now has a bounded reference pipeline: [service dependencies](service-dependencies.md)
uses eight dispatcher-owned continuations over one explicitly connected provider.
Declared acyclic path validation, queued cancellation, unknown-result propagation
and stop-before-provider-quiescence preserve the existing ownership boundaries.
Local workers remain independent; synchronous client/libc wrappers are unchanged.
This initial implementation forwards transforms and retains copied control with
copied/shared payloads; it does not add arbitrary fan-out callbacks or a dynamic
dependency graph. See the dedicated contract for trusted-path limitations.

Pipeline validation passed the full host suite, BIOS userspace,
required-MWAITX/AUTO/masked BIOS service execution, required-MWAITX UEFI, and the
BIOS/UEFI production demo. The
UEFI required run recorded 1796 worker and 3104 dispatcher hardware attempts,
with zero PAUSE fallback; masked AUTO recorded zero hardware attempts. Production
forwarded 32 transforms with a peak of eight continuations and reclaimed both
services' logical credits. The demo targets now use SERVICE_TEST_MEMORY=512M for
OVMF/GRUB image-loading headroom; the old 128M UEFI profile failed before kernel
entry. Logs are under `build/dependency-*.log`; no performance claim follows.

Next: measure queue/dependency/wake-to-run costs and implement optional adapter
code lifetime. Cross-provider shared controls need
separate admitted lifetime and authority; no writable event is shared across
untrusted providers. UINTR remains unavailable on this host, and functional runs
do not establish physical N100 WAITPKG behavior or a performance result.

Step 4 instrumentation has begun: PERF_TESTS-only counters now separate frontend
acceptance-to-publication queue residence, publication-call duration, submission
return to known-result observation, and observation to local retirement. Fixed
slot timestamps survive unpublished retries without duplicating samples. Queue
samples include subsequently unknown tokens; result samples censor unknown and
unfinished work. The dedicated contract records these different denominators.

The opt-in demo passed on the 9950X with 32 submission and known-result samples
(`build/dependency-queue-timing.log`). SERVICE_DEMO_PERF=0 keeps instrumentation
absent. These are functional accounting checks, not pinned performance results.
Scheduler wake-to-run separation and the planned workload comparisons remain
pending; no scheduler handoff or donation is implemented.

The pinned dependency screening runner is implemented as `benchmark-dependency`
and `tools/service_benchmark.py --dependency`. Two sequential same-LLC 9950X runs
passed verified affinity, common-TSC/CPL3 capability and actual MWAITX worker
attempts in both services, with zero service PAUSE fallback. All 32 queue and
known-result samples were present. Evidence is retained under
`build/dependency-screen/run-{1,2}`. These short AUTO runs have no warmup or payload
isolation and do not replace the planned workload comparisons or wake-to-run
instrumentation; no scheduler change is justified by these measurements alone.

Placement screening now has a sequential rotating matrix runner. Three rounds
across same-LLC cores, split LLCs and SMT siblings passed all nine qualification
and affinity gates on the 9950X with one unchanged image. Evidence and topology
are under `build/dependency-placement-1`; the phase table and limitations are in
`docs/service-dependencies.md`. Median result-wait means increased from same-LLC
to split-LLC to SMT in this short workload. This does not establish causation or
justify scheduler handoff/donation. Warmed workload comparisons and wake-to-run
attribution remain pending.
