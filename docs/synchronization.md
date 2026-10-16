# Synchronization and wait policy

Stage 4 adds normal, error-checking and recursive pthread mutexes, condition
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
mutexes track depth and return EAGAIN on overflow. Robust and priority-protocol attributes return ENOTSUP. Process-shared attributes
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

CLOCK_REALTIME remains the POSIX default for condition attributes, but tunix has
no wall-clock implementation yet. Realtime timed waits return ENOTSUP rather than
interpreting wall time as time since boot. Use pthread_condattr_setclock with
CLOCK_MONOTONIC, or the explicit pthread_cond_clockwait, pthread_mutex_clocklock,
pthread_rwlock_clockrdlock/clockwrlock, and sem_clockwait interfaces. Their times
are absolute monotonic deadlines, preserved across signals/retries. Invalid or
overflowing times are rejected. Negative seconds are expired deadlines, clamped
to boot time zero for the kernel ABI. Immediate mutex/semaphore acquisition may
succeed with an expired deadline. Condition timeout still releases/reacquires.
This is a POSIX-oriented subset, not full conformance to clock-selection options.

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

Native and VM measurements favor MWAITX for semaphore/condition handoffs, so
automatic selection prefers it there after CPL3 and common-TSC qualification.
Unrelated mutexes, RW locks, once and internal metadata locks retain PAUSE/futex
because the VM lock results were mixed. Condition metadata locking and its mutex
reacquisition use the handoff preference: stage-6 comparisons demonstrated a
consistent benefit for those specific lock paths. Explicit diagnostic modes still apply to all
primitives; AUTO benchmarks exercise the production per-primitive selection.
WAITPKG remains selectable in diagnostic builds pending real execution and timing
coverage. Otherwise automatic selection uses PAUSE/futex. Diagnostic builds
(SELF_TESTS or PERF_TESTS) expose `<tunix/sync.h>` for quiescent-phase selection of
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

## Benchmarks and reproduction

```sh
make test-sync                         # Full userspace regression plus synchronization
make test-sync USER_TEST_CPUS=1         # Prompt parking on one CPU
make test-sync USER_TEST_CPUS=16
make benchmark-userspace USER_TEST_CPUS=4
make benchmark-userspace USER_TEST_CPUS=16
make test-user-waits                    # Native Linux host helper tests/measurements
build/tests/user_wait_test 1700         # Optional per-attempt tick budget, 1..4096
```

The guest benchmark runs with SELF_TESTS=0, SCHED_DEBUG=0, PERF_TESTS=1 on the fixed
QEMU/KVM executable. It creates workers before each workload's measurement phase,
warms up twice, then records nine samples. Workloads cover one shared lock, short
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
searches, and matched wakes are notification claims, not context switches. Guest CPU-time,
context-switch and energy attribution are not implemented. Scheduler-dependent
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

## Current evidence and limits (2026-10-14–15)

The current host reports Ryzen 9 5950X, Linux 7.2.10-waffle-xanmod1 and QEMU 11.1.2.
Native CPUID advertises MWAITX and native CPL3 tests execute it. KVM's supported
CPUID API still omits MWAITX. The local QEMU submodule now supports gated native
passthrough using the existing KVM interception-disable capability; **no host
kernel patch was needed**. WAITPKG remains unavailable on this machine.

### MWAITX VM experiment (2026-10-15)

The QEMU change names CPUID.80000001:ECX[29] and exposes it only when the actual
host advertises it, `cpu-pm=on` is selected, and KVM supports disabling MWAIT
exits. AMD SVM shares those intercepts with MONITORX/MWAITX. MWAITX is marked
non-migratable and has no TCG implementation. Use `host,migratable=off`; the
explicit `mwaitx=off` override still works. There is no unconditional feature-bit
fabrication or tunix admission relaxation. QEMU's existing cpu-pm control also
disables other supported idle exits, so comparisons between wait policies use
one common cpu-pm configuration.

All four experiment stages completed:

1. The `qemu/` fork built from its v11.1.2 base. Builds now use the submodule,
   preserve local patches, and keep outputs under `build/tools/qemu-build`.
2. Full userspace/synchronization suites passed with MWAITX qualified at CPL3 on
   1/4/16 vCPUs, including TLS, CET, PKRU, signals and process lifecycle. The
   one-vCPU library policy still parks promptly. No-cpu-pm and explicit masking
   boots reported `cpuid=0 usable=0` and passed. Explicit enforced MWAITX was
   rejected without cpu-pm and under TCG. SELF_TESTS=0/SCHED_DEBUG=0/LOG_LEVEL=0
   reached ring 3 and the keyboard prompt with cpu-pm enabled. Masking ordinary
   MONITOR with `host,migratable=off,monitor=off` also exercised the kernel
   MONITORX/MWAITX idle fallback: IPI/timer/work wake checks and the full
   userspace suite passed.
3. A production-helper timing experiment measured median durations of
   5,916 / 67,592 / 264,146 TSC ticks for 4,096 / 65,536 / 262,144-tick budgets
   on four vCPUs. A producer delayed 20 us before storing; 249/256 observations
   saw the store on return on a different vCPU, with median 69,802 ticks. An
   already-changed word returned in about 306 ticks. Sixteen-vCPU results were
   similar (248 qualifying store observations). These longer budgets are test
   inputs only; production retains its 4096-tick/500-ns cap.
   QMP snapshots of KVM's per-vCPU counters across one million helper attempts
   recorded 55,535 total exits on four vCPUs and 78,364 on sixteen. Counts include
   background interrupts, MMIO, sampling and a grace period; they are not exact
   MWAITX-specific counts. They rule out an exit for every wait instruction in
   this run, while timer scaling/store shortening establish effective waiting.
4. Park, PAUSE and MWAITX ran the same synchronization workloads with two warmups
   and nine samples per case, on four and sixteen vCPUs. Selected medians:

   | Guest CPUs | Workload | Park ns/op | PAUSE ns/op | MWAITX ns/op |
   | --- | --- | ---: | ---: | ---: |
   | 4 | Two-thread semaphore ping-pong | 5947.90 | 5912.31 | 476.24 |
   | 4 | Two-thread condition ping-pong | 6100.06 | 5919.40 | 2098.86 |
   | 16 | Two-thread semaphore ping-pong | 6000.62 | 5972.92 | 464.61 |
   | 16 | Two-thread condition ping-pong | 6012.68 | 5994.52 | 2057.61 |

   Four-vCPU semaphore futex waits fell from ~1/op to 0.0022/op, and condition
   waits to 0.0112/op. Mutex/RW results were mixed; independent-lock controls
   had zero waits/attempts but variable timings, showing scheduling/placement
   noise. These VM results support the bounded handoff policy, not a universal
   throughput, residency, CPU-time or energy claim. No scheduler changes were made.
   A second complete run at each guest size reproduced ~467–468 ns semaphore
   handoffs and ~2093–2098 ns condition handoffs with MWAITX. The repeat artifacts
   (`bench-four-repeat/`, `bench-sixteen-repeat/`) also retain QEMU revision/diff
   and executable/image SHA-256 hashes.

Reproduce the instruction/exit experiment and benchmarks:

```sh
make qemu-build
make test-mwaitx USER_TEST_CPUS=4
make test-mwaitx USER_TEST_CPUS=16
make -j4 disk BUILD_DIR=build/sync-benchmark SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=1
python3 tools/sync_benchmark.py --disk build/sync-benchmark/images/tunix.img \
  --cpus 4 --cpu-pm --output build/mwaitx-bench-four
python3 tools/sync_benchmark.py --disk build/sync-benchmark/images/tunix.img \
  --cpus 16 --cpu-pm --output build/mwaitx-bench-sixteen
```

The first experiment's raw artifacts are under `build/mwaitx-investigation/`:
`four/`, `sixteen/`, `bench-four/`, `bench-sixteen/`, and fallback/production logs.
`tools/mwaitx_test.py` retains raw serial, QMP snapshots, deltas and binary hash.
Its timing thresholds qualify this experiment on the current hardware; failure
can mean spurious wakes or host noise and does not by itself establish a KVM bug.
The delayed-store experiment is statistical: it uses the unmodified production
helper and cannot handshake at the exact instruction boundary. Cross-vCPU,
non-migrating samples and the unchanged/prechanged controls limit that ambiguity.

A native sample with a 1700-tick budget (about 500 ns on this host) measured roughly
2.1 ms for MWAITX versus 4.4 ms for immediate parking over 200,000 contended lock
operations; worker CPU time was about 4.1 ms versus 8.7 ms. This narrow two-core
harness supports the initial MWAITX preference, not a universal performance claim.
The independent-lock control issued no futex calls or hardware attempts.

The kernel futex hash previously used only address bits 2..7: every lock spaced
256 bytes apart collided. Full-key mixing now spreads cache-line/page-aligned
objects across the same 64 buckets. Host distribution tests cover multiple strides;
guest tests construct real collisions under the new hash and retain isolation/wake
count checks. In one 16-vCPU paired-lock sample set, scans fell from 16,240 to 474
for comparable matched wakes (299 vs 298). Timing was variable, so no throughput
improvement is claimed from that comparison. No scheduler policy was changed.

Correctness tests cover 12-thread contention, mutex ownership/attributes, condition
binding/broadcast/ping-pong/timeout races and reacquisition, nested once exit recovery,
semaphore overflow/interruption/token accounting, recursive readers, timed RW locks and mixed RW
exclusion, zero wait/wake calls on uncontended paths, actual futex collisions,
forced available backends, and probe-fault recovery. Full lifecycle/TLS/CET/PKRU
regressions remain required. Arbitrary application post-fork safety, cancellation,
robust/shared synchronization, priority protocols, named semaphores, wall time and
fair RW policies remain deferred. Stage 6 can add larger statistical runs,
per-thread scheduler/CPU-time telemetry and capable-hardware WAITPKG validation.

## Consolidated diagnostics and benchmarks (stage 6)

`make test-thread-runtime` runs the host checks, 1/4/16-vCPU userspace matrix,
forced xstate backends, CET negative tests and production boot sequentially.
`USER_TEST_CPU_PM=1` enables native waits for `test-userspace` and
`benchmark-userspace`; unavailable optional backends remain explicit skips.
AUTO is now benchmarked alongside forced park/PAUSE/MWAITX/WAITPKG. The runner
rejects unexpected hardware attempts on AUTO mutex/RW/independent-lock workloads.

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

### Final policy and follow-up evidence

The first stage-6 matrix isolated an additional condition-path gain: keeping
condition metadata and mutex reacquisition on PAUSE made AUTO handoffs take
~4–5 us while forced MWAITX took ~2.1 us. Extending the handoff preference to
those specific lock acquisitions produced the following final-policy medians:

| Guest CPUs | Workload | AUTO ns/op | Park ns/op | PAUSE ns/op |
| --- | --- | ---: | ---: | ---: |
| 4 | Semaphore ping-pong | 495 | 7154 | 6838 |
| 4 | Condition ping-pong | 2185 | 7327 | 6836 |
| 16 | Semaphore ping-pong | 568 | 6060 | 6014 |
| 16 | Condition ping-pong | 2872 | 6057 | 6065 |

Raw samples, telemetry and metadata are in `build/stage6-bench/handoff-{4,16}`.
Unrelated mutex/RW results remain mixed, so their AUTO policy remains PAUSE/futex.
The final handoff policy passed userspace tests at 1/4/16 CPUs and production
boot (`build/stage6-handoff-test-*.log`, `build/stage6-production.log`).

Create/join medians in the initial stage-6 matrix were ~1.08–1.40 ms/operation,
while batched detached creation was ~56–630 us/operation with ~0.84–1.25 ms to
observe final reclamation. There is a concrete underlying follow-up candidate:
`kernel/proc/userspace.cpp::maintenance` sleeps for 1 ms between retirement scans.
This is consistent with the join/reclamation quantization, not an isolated causal
measurement. An event-driven notification after off-stack retirement could wake
BSP maintenance promptly while retaining a periodic fallback and its exclusive
creator-reference ownership. Measure that independently before attributing a
speedup; it does not require changing scheduler policy. No retirement mechanism
was changed as part of this six-stage implementation.


## Process-shared objects

Shared mutexes, RW locks and semaphores select backing-object/offset futex keys.
Shared conditions use a metadata lock, waiter count and 64-bit change sequence
instead of pointers to another process's waiter stack. They permit spurious
wakeups and require the application to obey POSIX dynamic mutex binding. Shared
condition waits require a shared mutex, release it only after enrollment and
reacquire it before returning, including on timeout. Kernel TIDs distinguish
owners across fork; the TCB supplies the identity without a syscall on acquisition.
Mappings and object lifetime remain the application's responsibility. Exiting while
holding a nonrobust shared lock does not recover it automatically. Quiescence is
required before destruction or unmapping.
