# Service notifications, dependencies and optional adapter lifetime

Approved direction (2026-11-03): include hardware-assisted notification in the
initial design, retain the current signed-launch/capability trust model, and
extend existing readiness, synchronization and loader mechanisms. The completed
dispatch audit is in [service-authority-audit.md](service-authority-audit.md).
Networking, automatic service code injection and continuous code sealing are
outside scope. This document records implementation status and remaining hardware qualification.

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

## Adapter/module lifetime

Implemented in [service-dispatch.md](service-dispatch.md): explicit versioned
native registration, loader dependency pins, atomic generation/count admission,
retryable cleanup outside locks and process-bound binding release without FD close.
Libc fork disables inherited registrations and keeps their pins through exec/exit;
fresh registrations use remaining slots. Raw fork retains the loader's existing
restriction on fresh loading, and shared-VM peers cannot invoke parent callbacks.

## Status and validation

Implemented mechanisms: coalescing pipe notifications, trusted-worker aggregate
shared events with combined event/FD waits, and bounded asynchronous dependencies.
The reference chain keeps upstream workers available while up to eight downstream
continuations are outstanding. Trusted declared paths reject known cycles; this
is not a general application deadlock detector. See [dependencies](service-dependencies.md).

Instrumentation separates queue residence, publication, dependency result observation,
retirement and aggregate scheduler wake-to-dispatch timing. Short and warmed
placement matrices passed verified same-LLC, split-LLC and SMT affinity on the
9950X, including common-TSC/CPL3 gates and actual MWAITX execution. The warmed
mode excludes 32 initial requests per client and records 256 phase samples. The
measurement document records results and denominators. No evidence currently
justifies changing EEVDF eligibility/debt or adding donation/handoff. Per-request
causal traces and payload-isolated experiments are follow-on performance work.

Optional UINTR implementation and qualification are blocked by available hardware: this 9950X reports UINTR=0. No UINTR
instructions, forced CPUID advertisement or unqualified delivery path are enabled.
The shared-store hardware wait and kernel-park paths remain the working backends.
UINTR implementation/qualification requires a capable host and migration,
CET/KPTI/xstate, revocation and abuse-limit tests described above.

Run host tests and VM profiles sequentially. Architecture changes require
required-MWAITX/AUTO/masked service execution on this AMD host (WAITPKG on N100),
with actual-attempt and common-TSC evidence. Loader changes additionally require
live loader and BIOS/UEFI stream tests. Use verified affinity and no concurrent
builds/stress for performance runs; raw results live under BUILD_DIR. Physical
N100 WAITPKG evidence is independent of these AMD runs.


2026-11-03 validation on the 9950X: full host and userspace suites passed;
BIOS/UEFI loaded-stream tests passed, including foreign binding-release refusal.
Required MWAITX recorded 1710 worker and 2932 dispatcher hardware attempts with
zero PAUSE fallback; AUTO and masked profiles passed separately. Logs are retained
under `build/adapters-*.log`. An intermittent OVMF startup stall occurred before
GRUB/kernel entry; the final UEFI rerun passed. This is not physical qualification.
