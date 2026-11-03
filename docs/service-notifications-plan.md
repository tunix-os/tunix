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

Step 1 is complete: the reference service uses a reusable process-private
notification helper over nonblocking CLOEXEC pipes. An atomic pending latch
coalesces publications; drain/clear precedes every covered-queue scan. Host tests
use actual pipes to cover burst coalescing, saturation and concurrent publication
against poll enrollment. Shared event enrollment, combined hardware waits,
asynchronous dependencies and loadable adapters remain subsequent steps.

Validation on the 9950X passed `test-service-notification` with ASan/UBSan,
`test-service-execution` under required MWAITX, AUTO and masked fallback, and
the production `test-service-demo`. Existing live enrollment/saturation and
startup-quota rollback fixtures also passed. Required MWAITX recorded qualified
common-TSC, 1751 worker/261 dispatcher hardware attempts and zero PAUSE fallback;
these qualify existing synchronization helpers, not a new hardware notifier.
Logs are under `build/notification-*.log`.

Step 2 foundation is implemented: [shared events](service-events.md) combine an
owning shared futex-key subscription, ordinary poll descriptors and an absolute
deadline. The cooperative userspace helper integrates qualified hardware waits
and an arm/recheck protocol. This avoids a separate endpoint/authority registry.
The reference runtime retains its existing copied-control protocol and pipe
completion notifier; cross-service shared-queue rollout remains to be integrated
with step 3's dependent-request ownership and bounded resource policy. UINTR
remains unavailable on this host and no performance result is implied.

Step 2 foundation validation passed the full host suite, live BIOS userspace,
required-MWAITX/AUTO/masked service execution, required-MWAITX UEFI service launch,
and the production service demo. The combined-wait fixture itself recorded 1036
hardware attempts and zero pauses in required BIOS/UEFI runs; masked AUTO recorded
zero hardware attempts. Evidence is under `build/event-*.log`. This validates the
native combined wait and cooperative helper, not a migrated multi-client protocol
or physical N100 WAITPKG delivery.
