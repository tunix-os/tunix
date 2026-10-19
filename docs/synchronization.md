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

AUTO prefers MWAITX, then WAITPKG, after CPL3 and common-TSC qualification.
Event waits (conditions, once, semaphores, internal metadata locks and shared
rings) use that hardware preference. Mutex/RW acquisition instead uses PAUSE/futex
when WAITPKG is the selected backend, including condition mutex reacquisition.
Pinned N100 measurements support this operation-class exception; MWAITX retains
its hardware preference because this host cannot measure it. This is a static
backend/operation policy, not per-object runtime training or a claim of optimal
selection for every application or WAITPKG CPU. If neither backend qualifies,
AUTO uses bounded PAUSE before futex parking. On the N100, WAITPKG remains the
AUTO backend for event waits. Explicit diagnostic modes still apply to all primitives; AUTO benchmarks exercise production selection.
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

## N100 validation (2026-10-18)

The current host has four Intel N100 cores, no SMT and one LLC. Use fewer than
four guest vCPUs for performance checks, normally two, and run them sequentially
without concurrent builds/stress. Spare cores reduce host interference; they do
not isolate measurements from host scheduling, frequency or other processes.
Vanilla QEMU v11.1.2 is intentional. The unavailable AMD MWAITX patch is not a
prerequisite for PCID or WAITPKG on this host.

The code paths have distinct roles:

- `kernel/arch/x86_64/features.cpp` enables CR4.PCIDE when enumerated. KPTI
  entry/return uses full-root tag 0 and restricted-root tag 1 with conditional
  no-flush CR3 loads. Scheduler/exec root replacement and tag recycling prevent
  reuse across unrelated address spaces; shootdowns invalidate both tags.
  Pthread syscalls and returns use the same kernel path, without a libc PCID API. Four-vCPU KVM tests passed `PCID-active=4`, warmed TLB replacement,
  shootdowns, CET/PKRU and the complete userspace/Bash suite. This is functional
  coverage, not an isolated measurement of PCID benefit.
- `kernel/arch/x86_64/cpu.cpp` sets IA32_UMWAIT_CONTROL to 4097 on every WAITPKG
  CPU (4096-tick cap, C0.2 disabled). It publishes the all-CPU capability
  intersection and qualified TSC rate. Kernel idle still uses separately gated
  MONITOR/MWAIT or HLT, not WAITPKG.
- `userspace/libc/wait.cpp` qualifies CPL3 execution before constructors, then
  selects the qualified AUTO backend or explicit `TUNIX_SYNC_WAITPKG` diagnostics.
  `wait_x86.S` executes UMONITOR/recheck/UMWAIT with a bounded deadline. Contended pthread mutex,
  condition, RW, once and semaphore paths reach this helper through `brief_wait`.
  Uncontended paths remain free of wait instructions. AUTO selects qualified
  MWAITX first, then WAITPKG; on this Intel host it therefore uses WAITPKG.
  TPAUSE is not used.

Before the hardware-first AUTO update,
`make -j2 benchmark-userspace BASH=0 USER_TEST_CPUS=2` passed with vanilla QEMU,
`host,migratable=off`, and no cpu-pm opt-in. The guest reported `cpuid=2 usable=2`
(WAITPKG), with MWAITX unavailable. In 28 WAITPKG workload groups, nine samples
each, diagnostic counters recorded 508,365 hardware helper attempts: 295,320 in
condition ping-pong and 98,270 in semaphore ping-pong, with additional mutex/RW
contention attempts. All 28 AUTO groups reported zero hardware attempts. Counters
measure helper attempts, not C-state residency, energy savings or store-wake
latency. This confirms that pthread diagnostics actually reach WAITPKG beyond
the startup probe. Those samples describe the previous AUTO policy.

Two-vCPU functional boots also passed the complete userspace/Bash suite with
`PCID-active=2`: one with WAITPKG (`cpuid=2 usable=2`), and one with
`host,migratable=off,waitpkg=off` (`cpuid=0 usable=0`). Logs are
`build/host-review/n100-pcid-waitpkg.log` and `n100-waits-masked.log`. The launch
profiles were checked against vanilla QEMU; none emits an unknown `mwaitx`
property. These initial review boots preceded the AUTO policy update.

Raw samples, image/emulator hashes and host metadata are in
`build/sync-benchmark/results-2/{serial.log,results.json}`; the build/run log is
`build/host-review/n100-sync-build-run.log`. Future tuning can use repeated
workload-specific comparisons and residency/store-wake measurements. The earlier
AMD timing tables below remain historical results.

After the initial hardware-first AUTO update, the full userspace/Bash suite passed again with WAITPKG
on two CPUs, with WAITPKG masked on two CPUs, and with WAITPKG on one CPU.
A deterministic empty-semaphore regression checks that AUTO actually invokes
qualified hardware waits on SMP, uses PAUSE when unavailable, and skips both on
one CPU. Existing uncontended-path checks still require zero waits and pauses.
PCID remained active in all three boots. Logs are
`build/host-review/n100-auto-{waitpkg,masked,single}.log`.

A two-vCPU benchmark of that initial hardware-first policy passed with `cpuid=2 usable=2`.
Its 28 AUTO groups (nine samples each) recorded 519,269 hardware helper attempts,
including mutex/RW contention, conditions, semaphores and paired locks. The
uncontended independent-lock groups recorded none. Selected two-thread medians:

| Workload | AUTO ns/op | PAUSE ns/op | Forced WAITPKG ns/op |
| --- | ---: | ---: | ---: |
| Shared mutex | 38.33 | 34.09 | 37.60 |
| Mixed RW | 57.26 | 47.12 | 58.80 |
| Condition ping-pong | 7442.23 | 7440.67 | 7395.99 |
| Semaphore ping-pong | 1487.71 | 7229.09 | 1446.13 |

This short VM comparison shows a semaphore-handoff improvement, essentially
unchanged condition throughput and overhead in these small mutex/RW cases.
It confirms AUTO reaches WAITPKG; it does not establish a universal speedup or
power/residency benefit. Raw samples and metadata are preserved separately at
`build/host-review/auto-waits-results/{serial.log,results.json}`. Both default
and benchmark builds passed the production GPR instruction audit.

### Pinned comparisons and selective AUTO (2026-10-18)

The synchronization runner now forwards `--vcpu-cpus` and `--helper-cpus` to
QMP-based placement. On this N100, vCPU 0/1 run on host CPUs 1/2; QEMU helpers
run on 0/3. QEMU starts paused, and a guest checkpoint before measurement allows
late-created KVM helpers to be moved off the vCPU cores. The runner verifies
placement before boot, at the checkpoint and at completion, retaining
`affinity.json` and its contents in `results.json`. A missed checkpoint or affinity
drift fails the run. This prevents vCPU migration and sharing cores with QEMU
helpers; Linux tasks and interrupts are not isolated from those cores.

Modes now run adjacently for each workload/thread count, with the first mode
rotated across cases. Each mode retains two warmups and nine samples. Of three
initial pinned boots, the first rejected the common TSC and correctly reported
`tsc_hz=0 usable=0`; it is excluded from WAITPKG comparisons. Both subsequent
boots qualified WAITPKG. In those two runs, across 2/4/8/16 guest worker threads,
forced WAITPKG cost 11–29% more than PAUSE for the shared mutex, 20–34% more for
mixed RW locks, and 16–47% more for the longer critical-section mutex workload.
Two-thread semaphore ping-pong was 4.4–6.2 times faster with WAITPKG. Condition
ping-pong changed little. Independent-lock controls execute no wait instructions
and still vary, so small differences are not evidence for policy changes.

AUTO therefore uses PAUSE/futex for pthread mutex/RW acquisition when its
qualified backend is WAITPKG. Other waits retain hardware preference; MWAITX
selection is unchanged. Explicit modes still bypass the policy exception.
The rule requires no per-object profiling, timing, new public ABI or production
counters. Paired-lock results at higher worker counts were mixed: this rule is a
measured compromise, not a per-call optimum. More workload types or another
WAITPKG CPU may warrant revisiting it.

The new `--require-backend waitpkg` option stops early and fails when the guest
reports WAITPKG unavailable, including a common-TSC qualification failure.
It does not force a feature or weaken admission. A masked-WAITPKG guest verifies
this rejection. Without this option, unavailable backends remain explicit skips
for general regression/benchmark use.

Baseline records are `build/host-review/pinned-hardware-first-{1,2,3}` (only 2/3
qualify), using the saved `build/host-review/hardware-first.img`. The selective
policy passes the full userspace/Bash suite with WAITPKG, with it masked, and on
one CPU; logs are `build/host-review/n100-selective-{waitpkg,masked,single}.log`.
Regression assertions cover mutex/RW PAUSE selection, semaphore hardware waits,
unavailable fallback and single-CPU parking. Both builds pass the GPR audit.

Two qualified selective-policy repetitions used the same pinned placement.
Pooled medians below include 18 samples per cell (nine per run), with two guest
worker threads. PAUSE/forced-WAITPKG controls come from the selective-policy runs:

| Workload | Hardware-first AUTO ns/op | Selective AUTO ns/op | PAUSE ns/op | Forced WAITPKG ns/op |
| --- | ---: | ---: | ---: | ---: |
| Shared mutex | 39.12 | 33.85 | 34.01 | 38.71 |
| Longer critical-section mutex | 174.12 | 129.92 | 128.92 | 184.27 |
| Mixed RW | 55.93 | 45.00 | 47.50 | 63.38 |
| Paired mutexes | 168.12 | 137.61 | 130.49 | 168.82 |
| Condition ping-pong | 7271.35 | 7274.06 | 7260.65 | 7285.98 |
| Semaphore ping-pong | 1348.06 | 1288.63 | 7179.57 | 1320.33 |

AUTO recorded zero hardware attempts in all mutex/RW workload groups and
399,775/382,938 attempts in condition/semaphore groups in the two runs.
Semaphore AUTO run medians varied from 1.03 to 1.79 us/op, illustrating remaining
scheduling noise even with pinning. These are instrumented KVM measurements,
not bare-metal or energy results. Samples, hashes and verified affinity are in
`build/host-review/pinned-selective-{2,3}`; the pooled table is also retained as
`build/host-review/pinned-wait-comparison.json`. Selective attempt 1 lacked common
TSC qualification and was stopped/excluded. The deliberate masked-feature
rejection is recorded in `build/host-review/pinned-required-masked`.

### Follow-up: rebenchmark AUTO on the MWAITX system

The backend asymmetry is intentional and remains an open benchmarking task:

| Operation in AUTO | Qualified WAITPKG backend | Qualified MWAITX backend |
| --- | --- | --- |
| Pthread mutex/RW acquisition, including condition mutex reacquisition | PAUSE/futex | MWAITX |
| Condition/semaphore/once waits, internal metadata locks and shared-ring waits | WAITPKG | MWAITX |

Both backends retain execution/common-TSC qualification, bounded attempts and
single-CPU parking. The N100 results justify only the WAITPKG exception; they do
not establish the best MWAITX lock policy. Earlier AMD mutex/RW results were
mixed, and the historical handoff-only policy differs from current AUTO.

When the MWAITX host is available again:

- Recover the required QEMU passthrough support on that host, enable cpu-pm,
  and require actual MWAITX qualification. Keep the N100's vanilla checkout.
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

## Historical AMD evidence and limits (2026-10-14–15)

The historical AMD host reported Ryzen 9 5950X, Linux 7.2.10-waffle-xanmod1 and QEMU 11.1.2.
Native CPUID advertised MWAITX and native CPL3 tests executed it. KVM's supported
CPUID API omitted MWAITX. The unpublished local QEMU patch supported gated native
passthrough using the existing KVM interception-disable capability; **no host
kernel patch was needed**. WAITPKG was unavailable on that machine.

### MWAITX VM experiment (2026-10-15)

This is historical AMD coverage. Its local QEMU patch was never pushed and is
unavailable on the N100, which uses vanilla v11.1.2 and has no MWAITX.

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

### Historical stage-6 policy and follow-up evidence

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
Unrelated mutex/RW results were mixed, so that historical AUTO policy kept them
on PAUSE/futex. The N100 AUTO policy above supersedes that selection.
The final handoff policy passed userspace tests at 1/4/16 CPUs and production
boot (`build/stage6-handoff-test-*.log`, `build/stage6-production.log`).

Create/join medians in the initial stage-6 matrix were ~1.08–1.40 ms/operation,
while batched detached creation was ~56–630 us/operation with ~0.84–1.25 ms to
observe final reclamation. Those historical runs used polling BSP maintenance.
Subsequent work removed polling, then replaced scans with CPU-local intrusive
retirement queues whose workers park on events and drain at most 32 items before
yielding. See task-scalability-plan.md for the current ownership and measurements;
the old timings do not describe the current implementation.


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
