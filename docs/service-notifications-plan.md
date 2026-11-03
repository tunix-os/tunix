# Optional UINTR and service extensions

Remaining work beyond the implemented [shared events](service-events.md),
[bounded dependencies](service-dependencies.md) and
[loadable adapter lifetime](service-dispatch.md#explicit-loadable-adapters).
These extensions are not prerequisites for using the existing service APIs.

## Optional UINTR delivery

Implement and qualify a UINTR backend that marks pending work while a receiver
runs other code; the runtime handles that work at safe points. UINTR is optional,
not part of the Zen 3/Tiger Lake baseline. Qualification requires capable hardware;
the validated 9950X profile reports UINTR=0. Never force CPUID advertisement or
execute unsupported instructions.

Enrollment must own supervisor tables and receiver state through migration,
fork/exec, revocation and teardown, preserving CET/KPTI/xstate. Initial handlers
must only record pending work: no ordinary locks, allocation, arbitrary callbacks
or recursive libc. Bound/coalesce delivery and provide revocation for abusive
peers. An interrupt neither schedules a blocked thread nor resolves dependency
cycles. Preserve the existing event, authority and lifetime contracts, including
kernel readiness for parked receivers.

Qualification must cover those lifecycle and abuse cases alongside required
hardware-wait, AUTO and masked-fallback service execution. Require common-TSC/CPL3
qualification and actual hardware-attempt evidence; AMD MWAITX results do not
qualify N100 WAITPKG or UINTR. See
[Intel's architecture overview](https://www.intel.com/content/www/us/en/support/articles/000102531.html)
and [prototype integration notes](https://github.com/intel/uintr-linux-kernel/wiki/Setting-up-User-Interrupts);
the latter describe an older prototype, not current Linux availability guarantees.

## Broader service composition

Future cross-trust shared-event integration needs a separately admitted event and
control lifetime for each connection. Do not expose one writable cooperative
aggregate to unrelated untrusted providers. Reuse scoped authority and existing
resource accounting rather than introducing a parallel registry.

Dynamic dependency graphs, multiple downstream edges, arbitrary operation/fan-out
adapters and general deadlock detection need separate design work. Preserve bounded
request ownership, cancellation/uncertainty semantics and progress for local work
and control traffic. Declared dependency paths must not become authority grants
or be treated as proof against undeclared cycles.

## Follow-on performance investigation

Add per-request causal wake traces and payload-isolated experiments to distinguish
scheduler delay from transport, copying and result-observation costs. Use the
[dependency measurement contracts](service-dependencies.md), verified affinity,
qualified hardware backends and sequential runs without concurrent builds/stress.

Scheduler donation or direct handoff is conditional research, not a committed
implementation step: require evidence of benefit before changing EEVDF eligibility,
debt or accounting, and retain lifecycle/failure tests and unrelated-work progress.
