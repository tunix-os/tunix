# Synchronization and wait policy

Libc provides normal, error-checking and recursive pthread mutexes, condition
variables, once, reader/writer locks, and unnamed semaphores. Public storage stays
at native ABI version 1. Objects must not be copied, unmapped or reinitialized
while in use. Destruction requires application quiescence; EBUSY diagnostics do
not make concurrent destruction safe. These APIs expect threads enrolled in the
pthread runtime, including its initial thread; a raw-clone bootstrap prefix is
not a complete compiler TLS/runtime environment.

## Semantics and implementation

Mutexes use acquire CAS on entry and release exchange on exit. The normal fast
path neither looks up the owner nor makes a syscall. States 0/1/2 mean unlocked,
locked, and locked with a possible wake obligation. Contention polls without
repeated cache-line writes for a short bounded interval, then marks state 2 before
parking. Unlock wakes one only when state 2 was present. This conservative bit
can cause an empty wake; it cannot be cleared by a timed-out waiter on behalf of
other waiters. Barging is allowed, and FIFO acquisition/starvation bounds are not
promised. Error-checking mutexes detect self-lock and foreign unlock; recursive
mutexes track depth and return EAGAIN on overflow. Robust and priority-protocol attributes
return ENOTSUP. Process-shared attributes
and semaphores are supported over actual shared mappings; see [IPC](ipc.md).

Private condition variables own a small sleeping metadata lock and a doubly linked queue
of stack-owned waiter nodes. Registration precedes mutex release. Signal selects
one unnotified node; broadcast selects every current unnotified node. Each node
has its own futex word, eliminating generation wraparound and unrelated waiter
wakeups. Signal completes the futex wake while holding the queue lock so the
node's stack cannot retire underneath it. Timeout and notification arbitrate
under that same lock; a claimed notification wins. No allocation or global lock
is needed. Wait always reacquires the supplied mutex after a successful release,
including on timeout. Dynamic binding to one mutex is enforced while waiters
remain registered. Recursive mutexes must have depth one at condition wait.
Application predicates still belong in loops; spurious returns remain permitted.

Once uses an acquire-load completed path, CAS initializer selection and sleeping
contenders. A TLS chain tracks nested active initializers. pthread_exit resets
these controls and wakes contenders before running key destructors, allowing
another initializer to retry. Returning publishes completion with release ordering.
Recursive initialization of the same control deadlocks; cancellation, unwinding
and general post-fork repair of application synchronization are not implemented.

Semaphores combine a 32-bit token count and a 32-bit waiter count in one aligned
64-bit atomic. Registration, token publication and consumption cannot miss each
other. sem_post is lock-free in userspace and async-signal-safe; it wakes at most
one waiter when the previous state recorded waiters. Maximum value is INT32_MAX;
overflow returns EOVERFLOW. sem_getvalue returns the nonnegative token count.
sem_wait/sem_clockwait can return EINTR, subject to the existing SA_RESTART syscall
policy. Ordinary pthread waits retry interruptions without returning EINTR.

RW locks combine the reader/exclusive state and waiter count in one atomic.
Reader preference permits recursive reads, including while a writer waits.
Continuous readers can starve writers; upgrades are unsupported. Phase completion
wakes all registered contenders because a shared futex queue contains both reader
and writer classes. This is an explicit initial policy, not a fairness promise.
Write ownership uses pthread identities for private locks and kernel TIDs for
shared locks; read ownership is the application's
responsibility. Uncontended read/write acquisition and release stay in userspace.

## Clocks

`CLOCK_REALTIME` is the default clock for standard timed mutex, condition,
rwlock and semaphore calls. Explicit `*_clockwait` and `*_clocklock` functions
also accept `CLOCK_MONOTONIC`. Condition attributes can select either clock.
Absolute deadlines remain in the selected clock domain across interruptions
and retries. Invalid or overflowing times are rejected. Negative seconds in
these timed synchronization calls represent expired deadlines. Available
mutexes, rwlocks and semaphores can still be acquired entirely in userspace.
Contended paths use the qualified short-wait policy before parking. A condition
timeout releases and reacquires its mutex.

The realtime park path registers a stack-owned wait in a CPU-sharded list and
arms the existing monotonic timer against a coherent wall-clock sample. A UTC
adjustment rechecks only admitted realtime waits and wakes them individually.
A step that crosses a deadline latches expiration. After a backward step, a
stale timer callback causes another wall-clock check. Each traversal holds a
shard lock for one waiter at a time, and newly registered waits never extend
an in-flight traversal. See [fast clocks](fast-clock.md).

## Hardware waits and qualification

The kernel's TU_ARCH_WAIT_CAPS still enumerates the all-CPU CPUID intersection.
TU_ARCH_WAIT_INFO additionally returns a versioned size, online CPU count and
qualified common TSC frequency (zero when unavailable). No hotplug is supported.
On WAITPKG CPUs the kernel programs IA32_UMWAIT_CONTROL on every CPU to cap waits
at 4096 TSC ticks and disable deeper C0.2 waits. It does not enable privileged
MONITOR/MWAIT for userspace or relax CET/PKRU permissions.

Before constructors, libc temporarily installs narrowly scoped SIGILL/SIGSEGV
probe handlers, executes each advertised backend at CPL3, and restores the mask
and dispositions. Recovery changes RIP only within the known helper ranges and
returns through the helper's genuine CALL/RET/shadow-stack pair. Unrelated faults
remain fatal. SELF_TESTS also injects UD2 to exercise recovery when optional wait
features are absent. CPUID alone never enables a backend.

The helpers perform monitor -> acquire recheck -> bounded wait, preceded by the
caller's value load. AMD uses MONITORX/MWAITX, EAX=0xf0 (C0), ECX=2 (timer only),
and strictly nonzero EBX. Intel uses UMONITOR/UMWAIT with C0.1 and an absolute TSC
deadline. Each attempt is at most 500 ns worth of qualified TSC ticks, capped at
4096 ticks; at most four attempts precede futex parking. Context switches, signals,
migration and lost monitor state cannot leave an attempt dependent on a store.
These instructions neither park the scheduler thread nor provide memory ordering.
One-CPU guests skip polling/wait instructions and promptly park. The PAUSE fallback
has the same four-attempt bound, including when common TSC qualification fails.

AUTO prefers MWAITX, then WAITPKG, after CPL3 and common-TSC qualification.
Event waits (conditions, once, semaphores, internal metadata locks and shared
rings) use that hardware preference. Mutex/RW acquisition instead uses PAUSE/futex
when WAITPKG is the selected backend, including condition mutex reacquisition.
Pinned N100 measurements support this operation-class exception; the
[9950X measurements](amd-validation.md#results-and-policy-decision) leave
MWAITX's hardware preference unchanged. This is a static
backend/operation policy, not per-object runtime training or a claim of optimal
selection for every application or WAITPKG CPU. If neither backend qualifies,
AUTO uses bounded PAUSE before futex parking. On the N100, WAITPKG remains the
AUTO backend for event waits. Explicit diagnostic modes still apply to all primitives; AUTO
benchmarks exercise production selection.
Diagnostic builds (SELF_TESTS or PERF_TESTS) expose `<tunix/sync.h>` for quiescent-phase selection of
park, PAUSE, MWAITX or WAITPKG, and thread-local wait/wake/hardware-attempt counters.
Unavailable backends return ENOTSUP; forcing them cannot override qualification.
Counters are absent from production, and uncontended operations do not consult
backend selection. Hardware counters count helper attempts, not measured residency
or power savings. TPAUSE was not added: current waits all have an address predicate.

References: [AMD APM Volume 3](https://docs.amd.com/v/u/en-US/24594_3.37),
[Intel SDM](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html),
[Intel UMONITOR performance guidance](https://www.intel.com/content/www/us/en/developer/articles/technical/software-security-guidance/technical-documentation/monitor-umonitor-performance-guidance.html),
and [POSIX condition clock waits](https://pubs.opengroup.org/onlinepubs/9799919799/functions/pthread_cond_clockwait.html).
A successful probe establishes legal execution, not effective residency: firmware,
microcode and virtualization can make waits return immediately.

## Development hosts and validation

Development uses both the N100 and 9950X; check which host is in use before
selecting backends and affinity. The N100 has four cores, one LLC and no SMT.
Use two guest vCPUs for performance
checks, with sequential VMs and no concurrent build/stress work. The maintained
v11.1.2-based QEMU fork retains its PCID/WAITPKG support and now includes guarded
native MWAITX passthrough. The [Intel return validation](intel-validation.md)
covers active PCID, required WAITPKG under BIOS/OVMF, AUTO and masked fallback
with the current terminal and storage integration. The 9950X provides
no-PCID and MWAITX coverage; see [AMD validation](amd-validation.md) for that
qualification and topology.

`features.cpp` enables PCID independently of INVPCID, using the same KPTI tags
and shootdown path for pthread syscalls as for other userspace. Kernel idle uses
separately gated MONITOR/MWAIT(X) or HLT. `cpu.cpp` programs IA32_UMWAIT_CONTROL;
libc `wait.cpp` and `wait_x86.S` qualify and execute CPL3 WAITPKG/MWAITX.

Synchronization regressions check AUTO mutex/RW PAUSE selection on WAITPKG,
event hardware attempts, unavailable-backend fallback, zero uncontended waits
and prompt single-CPU parking. The pinned evidence motivating the static AUTO
exception is in [historical notes](historical_notes.md#n100-selective-waitpkg-policy).
Instruction qualification establishes execution legality, not power savings or
a universal performance gain.

The benchmark runner verifies QMP vCPU/helper affinity before boot, at its
pre-measurement checkpoint (repinning late KVM helpers), and at completion.
N100 placement is vCPUs 1/2, helpers 0/3. It preserves `affinity.json` and rejects
missing checkpoints or drift. Unrelated Linux work/interrupts remain possible.
Modes run adjacently per workload/thread count with rotating first mode, two
warmups and nine samples. `--require-backend waitpkg` rejects unqualified
common-TSC/CPL3 runs; it never forces unsupported features.

### Follow-up: rebenchmark AUTO on the MWAITX system

The backend asymmetry is intentional. The [9950X comparison](amd-validation.md#results-and-policy-decision)
retains it: event handoffs improved, but lock and service results depended on workload
and placement. The protocol below remains useful for future repeated measurements:

| Operation in AUTO | Qualified WAITPKG backend | Qualified MWAITX backend |
| --- | --- | --- |
| Pthread mutex/RW acquisition, including condition mutex reacquisition | PAUSE/futex | MWAITX |
| Condition/semaphore/once waits, internal metadata locks and shared-ring waits | WAITPKG | MWAITX |

Both backends retain execution/common-TSC qualification, bounded attempts and
single-CPU parking. The N100 results justify only the WAITPKG exception; they do
not establish the best MWAITX lock policy. Earlier AMD mutex/RW results were mixed; their policy
and measurements are
retained in [historical notes](historical_notes.md#amd-mwaitx-experiment).

AMD comparison protocol (retain it when repeating on a new host):

- Use the maintained fork's guarded native passthrough, enable cpu-pm, and
  require actual MWAITX qualification on the host.
- Repeat pinned comparisons of current AUTO, forced PAUSE, immediate parking
  and forced MWAITX, retaining raw samples, image/emulator hashes and verified
  affinity. Use two guest vCPUs initially, distinct host cores and separate
  helper cores chosen from that host's topology; do not assume the N100 IDs.
- Compare shared/longer-critical-section/paired mutex and mixed RW workloads
  across guest worker counts, with independent locks as a noise control.
  Retain condition/semaphore handoffs to detect regressions from changing
  condition mutex reacquisition. Check throughput, sampled tails and futex
  rates across repeated qualified boots.
- If PAUSE wins consistently for MWAITX mutex/RW acquisition, benchmark a
  candidate AUTO exception against current AUTO before adopting it. Do not
  copy the Intel exception solely for symmetry. Run synchronization regressions,
  unavailable-backend fallback and single-CPU tests after any policy change.

Use `USER_TEST_CPU_PM=1 SYNC_BENCH_REQUIRE_BACKEND=mwaitx` with
`make benchmark-userspace BASH=0 USER_TEST_CPUS=2`, plus host-appropriate
`SYNC_BENCH_VCPU_CPUS` and `SYNC_BENCH_HELPER_CPUS`. An unavailable backend or
failed common-TSC qualification is not performance evidence.

## Benchmarks and reproduction

```sh
make test-sync                         # Full userspace regression plus synchronization
make test-sync USER_TEST_CPUS=1         # Prompt parking on one CPU
make test-sync USER_TEST_CPUS=16
make benchmark-userspace USER_TEST_CPUS=2 \
  SYNC_BENCH_VCPU_CPUS=1,2 SYNC_BENCH_HELPER_CPUS=0,3 \
  SYNC_BENCH_REQUIRE_BACKEND=waitpkg # Reject unqualified comparison boots
make test-user-waits                    # Native Linux host helper tests/measurements
build/tests/user_wait_test 1700         # Optional per-attempt tick budget, 1..4096
```

The guest benchmark runs with SELF_TESTS=0, SCHED_DEBUG=0, PERF_TESTS=1 on the fixed
QEMU/KVM executable. It creates workers before each workload's measurement phase,
warms up twice, then records nine samples. Modes are compared adjacently for
each workload/thread count; the first mode rotates across cases to reduce order
bias (`interleaved_modes=1` in metadata). Workloads cover one shared lock, short
critical work, independent and striped 256-byte-spaced locks, contending lock pairs,
condition/semaphore ping-pong and 1:7 writer/reader mixing. Thread counts are
1/2/4/8/16; handshakes use two threads. Each worker performs 4096 operations/sample.
Samples include overall elapsed time, operation count, sampled p50/p95/p99 operation
latency (RDTSCP every 64 operations), library futex calls/hardware attempts, and
kernel futex admissions/scanned nodes/matched wakes. Latencies include timestamp
and instrumentation cost, and lock samples cover acquisition plus critical work
and release. Migration-crossing timestamp samples are discarded; latency percentiles are
reported unavailable when no qualified TSC samples exist. No time-based
correctness thresholds are imposed.

`tools/sync_benchmark.py` retains serial.log and results.json, including raw samples,
CPU flags, host/kernel and QEMU versions, allowed host CPUs and guest topology,
under `build/sync-benchmark/results-N`. Kernel counters are per-CPU, read-only,
system-wide diagnostics compiled only with PERF_TESTS; their deltas include the
small start/completion barrier and background runtime traffic. Scans count wake
searches, and matched wakes are notification claims, not context switches. Per-thread guest
scheduled-time diagnostics are described below; host
residency and energy attribution are not implemented. Scheduler-dependent
latencies are reported without changing scheduler policy. Run comparisons serially
on an otherwise quiet host; do not rebuild an image while it is running.

The native host harness links the **production assembly helpers**, probes both
allowed test CPUs in bounded children, tests timer expiration and a prior store,
and measures a small two-thread 0/1/2 lock harness against Linux futex parking.
It reports nine-sample median/max elapsed time, summed worker thread CPU time, and
aggregate wait/wake/attempt counts for 200,000 operations per sample. This harness
is neither execution coverage for the full tunix libc nor a tunix kernel timing
result. Unavailable instruction families are explicitly reported, not passed as
executed. The process CPU affinity is confined to the chosen allowed CPUs for
worker/probe threads; no host kernel settings are changed.

Workload ideas draw from [sysbench's mutex test](https://github.com/akopytov/sysbench/blob/master/src/tests/mutex/sb_mutex.c),
[lmbench's semaphore handshake](https://github.com/intel/lmbench/blob/master/src/lat_sem.c),
and the [LOCKIN lock benchmark family](https://github.com/LPD-EPFL/lockin), related
to the libslock work. These are small tunix-specific algorithms, not ports of the
suites, and results are not comparable to those projects' published scores.

## Thread-runtime diagnostics and benchmarks

`make test-thread-runtime` runs the host checks, 1/4/16-vCPU userspace matrix,
forced xstate backends, CET negative tests and production boot sequentially.
`USER_TEST_CPU_PM=1` enables native waits for `test-userspace` and
`benchmark-userspace`; unavailable optional backends remain explicit skips.
AUTO is now benchmarked alongside forced park/PAUSE/MWAITX/WAITPKG. The runner
rejects AUTO hardware attempts without a qualified backend or on a single CPU.

`TU_ARCH_THREAD_STATS` is a read-only, versioned **current-thread** snapshot of
scheduled nanoseconds, dispatches, IRQ-return preemptions, CPU migrations and
parks. It returns ENOTSUP outside SELF_TESTS/PERF_TESTS. Accounting is local to
the running thread/CPU, with IRQ exclusion for snapshots; no global timestamp or
counter is updated on each switch. Each dispatch interval starts immediately
before the context switch and ends on return to the idle continuation. It
includes kernel/IRQ execution and host vCPU descheduling, but excludes guest
blocked/run-queue time. It is guest scheduled wall time, not host CPU residency,
user-only CPU time, host steal accounting or energy. Fields and switch-time reads
compile out of production. No scheduler policy was changed.

Synchronization samples now retain these per-worker deltas, throughput and
wait/park/dispatch ratios. Kernel futex scans/matched wakes remain separate from
actual dispatches; they do not directly count unrelated runnable-thread wakeups.
The Python runner additionally records aggregate host child CPU seconds for the
whole boot/benchmark/runner process tree, not per workload, plus xstate backend,
mask and image bytes. Keep that distinction when comparing CPU cost.

Lifecycle workloads report 32 create/join operations or a batch of 32 detached
creations per sample, with 2 warmups and 9 recorded samples. They record sampled
operation latency percentiles/max and time until runtime mappings return to a
warmed baseline. Detached reclamation observation polls every 100 us and therefore
includes polling/scheduling delay. Compiler TLS and key TLS each run 100,000
accesses per sample; their distributions are sample means rather than per-access
tail samples. Runtime snapshots report current/peak owned mapping bytes and live
application threads (excluding the reaper); mapping bytes are reserved virtual
storage, not RSS. Peaks are process-lifetime high-water marks, reset to surviving storage/live
counts in a fork child. Every sample
requires baseline recovery rather than accepting monotonically growing storage.

SELF_TESTS additionally exercises the last legal thread/key generation and
permanent exhaustion, telemetry monotonicity/park accounting and EFAULT handling.
Existing tests cover stack guards, failure rollback, detached teardown, key
reuse/destructors, signal/timeouts, exact futex keys and collisions, once exit,
TLS, errno, fork/exec, CET and PKRU. Native helper tests remain separate from VM
results. Timing variation is reported, not used as a synchronization correctness
threshold; the dedicated MWAITX qualification experiment has its own explicit
hardware-effectiveness thresholds.

## Process-shared objects

Shared mutexes, RW locks and semaphores select backing-object/offset futex keys.
Shared conditions use a metadata lock, waiter count and 64-bit change sequence
instead of pointers to another process's waiter stack. They permit spurious
wakeups and require the application to obey POSIX dynamic mutex binding. Shared
condition waits require a shared mutex, release it only after enrollment and
reacquire it before returning, including on timeout. Both condition modes
resolve a pending deferred cancellation before removing the waiter. A canceled
waiter passes on a concurrent notification before reacquiring the mutex and
running cleanup. The completion check uses the libc TCB. Kernel TIDs distinguish
owners across fork; the TCB supplies the identity without a syscall on acquisition.
Mappings and object lifetime remain the application's responsibility. Exiting while
holding a nonrobust shared lock does not recover it automatically. Quiescence is
required before destruction or unmapping.
