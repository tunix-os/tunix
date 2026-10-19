# Pthread runtime implementation history

This document records the 2026-10-14–15 thread-runtime implementation and its
historical measurements. It is not the current host setup guide. Later scheduler,
IPC, task-scalability and Bash work supersedes the original capacity, ownership
and build assumptions. Use [design.md](design.md), [userspace.md](userspace.md),
[task-scalability-plan.md](task-scalability-plan.md), [bash-port.md](bash-port.md)
and [synchronization.md](synchronization.md) for current contracts. The N100 uses
vanilla QEMU v11.1.2; the historical MWAITX patch was not pushed. Performance
checks on the N100 use two vCPUs, and PCID/WAITPKG coverage is recorded in the
current design and synchronization docs. The current libc AUTO policy prefers
qualified MWAITX, then WAITPKG, with PAUSE/futex fallback. WAITPKG-backed
mutex/RW acquisition uses PAUSE/futex after pinned N100 comparisons. These
policies supersede the handoff-only policy recorded below.

The historical implementation sequence follows. Stages 1 and 2 were committed
as `e2eee62`.
Stage 3 is committed as `94932f6`; stage 4 and measured wait defaults are committed
as `c6219ed`, with the QEMU passthrough commit `4dbb133bcd` recorded by its gitlink.
Stages 5 and 6 are complete: ordered atfork, audited
libc/once recovery, diagnostic execution accounting, lifecycle/TLS benchmarks and
a consolidated validation matrix. The final condition handoff policy also uses
qualified waits for its internal lock and mutex reacquisition. The six-stage
native subset is complete; optional hardware coverage and broader POSIX features
remain explicit limits. The later development default is CPU-local EEVDF with
bounded LLC assistance; FIFO remains an explicit experiment.

Read `AGENTS.md`, `README.md`, `docs/design.md`, `docs/userspace.md`, and the relevant
source before editing. Source and Makefiles determine behavior. This handoff is
stored in Git so continuation does not depend on account-specific chat history.

## Objectives and settled decisions

- Build a clean, scalable, performant native pthread runtime over 1:1 kernel
  threads. Current scheduling uses CPU-local EEVDF with bounded LLC assistance.
- Uncontended synchronization must execute entirely in userspace. Contended
  operations can use bounded hardware-assisted waits, then futex parking.
- Preserve always-on kernel/user CET shadow stacks, inherited PKRU, TLS, and all
  enabled extended state across creation, blocking, preemption, migration,
  signals, fork, exec, and termination. Do not disable security to simplify libc.
- Hardware admission is feature-based: the current minimum is Zen 3/Tiger Lake
  class, with mandatory INVPCID, SMEP/SMAP, CET shadow stacks, and PKU. Kaby Lake
  lacks CET. PCID remains optional and xAPIC fallback remains necessary.
- Prefer AMD MONITORX/MWAITX or Intel WAITPKG where usable and measurements justify
  it. Keep a simple PAUSE/futex fallback; do not spend disproportionate effort
  optimizing it. Detect capabilities rather than relying on generation names.
- Build and test incrementally. Resolve routine details autonomously; discuss
  genuine architectural changes. Do not claim full POSIX/Linux compatibility.
- Current capacity is 32 CPUs; default H1/FIFO admission allows 4096 threads,
  1024 kernel owners and 1024 MiB of charged storage. H2 retains smaller limits.
  Account for reserves, workers, reapers and retired-but-held objects; see the
  task-scalability plan for accounting and historical 65,536-task qualification.

## Recent implementation history

| Commit | Result |
| --- | --- |
| `c5c1cfd` | Concurrent demand-paged VM, KPTI, native PIE and startup dynamic linking |
| `700ccfb` | Kernel/user CET shadow stacks, PKRU preservation, mandatory INVPCID/CET/PKU, local QEMU 11.1.2 build |
| `e2eee62` | Pthread/TCB declarations, targeted futex queues, monotonic deadlines, atomic retirement completion, wait capability query |
| `94932f6` | Pthread lifecycle/attributes/keys, reusable startup TLS, detached reclamation and lifecycle regressions |

Earlier completed foundations include SMP preemptive kernel/user scheduling,
APIC interrupts/timers, IRQ workers, waits/mutexes/joins, physical and virtual
allocation, COW fork, clone, exec/exit/wait, basic signals, VFS/devfs, and PS/2
terminal input. Later work added the IPC subsets and native Bash. Persistent
filesystems remain separate future work. The earlier five VM/isolation/loader
areas have implemented initial
contracts, with limits recorded in `docs/userspace.md`.

## Stage 1 implemented ABI and lifetime foundations

`userspace/include/pthread.h` reserves native version-1 opaque types, static
initializers, attributes, lifecycle/key APIs, and core mutex/condition declarations.
Stage 3 now defines the lifecycle/key/attribute functions. Public synchronization
functions are implemented in stage 4; atfork is implemented in stage 5.
The previously implemented pthread_sigmask is available. Pthread-style functions
return an error number directly; ordinary libc syscall wrappers use errno.

`include/tunix/tls.h` defines the bootstrap prefix: FS:0 is the self pointer,
FS:8 is the 32-bit errno field, followed by reserved padding. Kernel startup and
raw clone callers currently promise only this prefix. Never read a complete
runtime TCB from an arbitrary raw-clone FS base.

`userspace/libc/thread_internal.hpp` records the intended private Control layout:
version/size, opaque pthread identity, kernel completion TID, lifecycle,
reclamation owner, result, ordinary-stack/TLS mappings, and future TLS/key data.
The lifecycle is preparing -> running -> exiting -> exited -> reclaimed.
Reclamation ownership is separate: joinable, join_claimed, or detached. These
are now active stage-3 runtime machinery.

On thread exit, a CPU-local retirement worker publishes clear-child-TID only after the
thread has left its stack/root, kernel thread storage is reaped, and its protected
user shadow mapping is released. Publication uses an aligned atomic release
store. A joiner must acquire-load zero and independently own reclamation
before freeing storage. Result publication alone is insufficient.

`store_word` in `kernel/mm/user_memory.cpp` implements checked four-byte atomic
stores under topology/page leases, including demand allocation and COW. It rejects
misalignment and disallowed mappings, including shadow stacks. Clone's parent and
child TID publications also use it. Completion memory must remain writable and
mapped until zero is observed; an invalid pointer cannot provide completion.

Exec separately clears its old image's completion word during image replacement;
this is not a joinable pthread exit. Reaper task-count publication remains after
cleanup so exec cannot replace the Space while sibling cleanup still uses it.

## Stage 2 implemented futex and deadline foundations

`kernel/proc/futex.cpp` now uses 64 cache-line-aligned buckets keyed by Space and
virtual address. Each stack-owned waiter has a private WaitQueue. FIFO insertion
and doubly-linked removal are constant-time; matching wake scans remain per bucket.
Waking one address no longer wakes every sleeper sharing its hash bucket.

Bucket ownership pins waiter/queue lifetime through notification. Lock order is
bucket -> wait queue -> thread -> run queue. Predicates and timeout callbacks must
never acquire the bucket lock. Registration followed by a nonfaulting value
recheck closes the lost-wakeup window. Pending-signal notification visits only
waiters whose thread has an interrupt request.

Removal arbitrates completion under the bucket lock. A wake claimed before
removal wins over concurrent timeout/interruption; otherwise the timeout or
interruption consumes no notification. Timer callbacks drain before the waiter
and its private queue leave scope. Object destruction/unmap/reuse still requires
application lifetime coordination. Shared-backing futex keys were subsequently
implemented; see ipc.md.

The ABI adds TU_CLOCK_GETTIME and CLOCK_MONOTONIC, plus native futex operation
TU_FUTEX_WAIT_MONOTONIC (256, optionally ORed with PRIVATE). It requires an absolute
monotonic timespec. Legacy WAIT retains relative timeout semantics. Invalid or
overflowing timespecs and the internal UINT64_MAX untimed sentinel are rejected.
Mismatch returns EAGAIN before timeout handling. Absolute deadlines survive
SA_RESTART; repeated relative restarts can extend an interval. CLOCK_REALTIME
is not implemented and must not be silently emulated with monotonic timestamps.

`tunix_wait_capabilities`, through TU_ARCH_WAIT_CAPS, returns the intersection of
MWAITX and WAITPKG CPUID bits across all online CPUs. CPU hotplug is unsupported.
The stage-2 query remains hardware enumeration only. Stage 4 adds separate
execution qualification, bounded helpers and measured dispatch policy.

## Stage 3 implemented reusable TLS and pthread lifecycle

The requirements below are implemented. Concrete contracts and limits are in
[docs/userspace.md](userspace.md#thread-runtime-stages-13). The native auxv TLS
handoff is `0x54550001`; descriptors/templates are read-only, and constructors run
after the initial runtime is installed. Lifecycle uses generation identities,
creator pins, kernel retirement completion, and one futex-driven detached reaper.
A pending bit avoids reaper event-counter wraparound. Self/key access avoids the
registry lock. Runtime mappings are serialized with fork; the child's caller keeps
its identity and key values while inherited helper/sibling resources are removed.
The initial ordinary stack remains loader-owned; caller-provided stacks remain
caller-owned. Last pthread exit invokes process atexit handlers. Raw-clone threads
are not included in libc's application-thread count.

Tests run throughout implementation. `make test-pthreads` now aliases the full
userspace suite; static PIE thread TLS is checked at keytest startup and required by that suite.
Failure injection and mapping-byte accounting are compiled only with SELF_TESTS.
No hardware-wait backend or public mutex implementation was added.


### Loader and TLS allocation

1. Define a bounded, versioned loader/libc TLS descriptor for static executables,
   static PIE, and the startup dynamic object graph. Choose an explicit handoff
   mechanism shared by both entry paths; do not expose ad hoc mutable ld.so globals.
2. Preserve variant-II TLS offsets and alignment and the existing prefix. Describe
   each module's initializer, initialized/zero byte counts, alignment, module ID,
   and thread-pointer-relative offset. Validate bounds and arithmetic.
3. Initialize each thread from module templates, not the creator's mutated TLS.
   Allocate/zero .tbss, install a complete Control, and make FS valid before any
   child code or signal handler can use errno or compiler TLS.
4. Integrate the existing __tls_get_addr and startup relocations with the same
   layout. Keep the descriptor extensible for future module growth, but leave
   dlopen/dlclose and dynamic TLS expansion out of this stage.
5. Register the initial thread and distinguish loader-owned, runtime-owned, and
   caller-owned mappings. Keep raw clone's smaller prefix contract valid.

### Lifecycle and storage ownership

Implement create/self/equal/exit/join/detach and supported attributes first. Thread
identity must be distinct from TID and protected against accidental reuse; use
stable owning references/generations rather than unsafe dereferences of freed
opaque handles. Keep registry critical sections short and out of hot lock paths.

Allocate guarded ordinary stacks and complete TLS before clone, with complete
rollback for every failure. Use the existing CET-compatible assembly trampoline
and CLONE_VM/SIGHAND/THREAD/SETTLS plus TID flags. The kernel creates the independent
shadow stack. The child can execute before create returns: initialization,
publication, creator references, and detach must tolerate that ordering.

Use a pointer-valued start routine and result; do not truncate pthread results to
the raw clone wrapper's int return. Returning from the start routine must enter
pthread_exit, not process-wide exit. Run key destructors, publish the result, and
invoke thread-only exit. Inherit the creator's signal mask and FP environment;
keep the child signal mask controlled until its TCB is valid.

Only one join/detach owner may claim reclamation. Define self-join, duplicate join,
already-detached, and stale identity behavior. Join waits for kernel completion
before unmapping stack/TLS; caller-provided stacks remain caller-owned.

Use a small userspace reclamation worker for detached threads. It must guarantee
eventual cleanup without a later pthread call, must not keep a logically finished
process alive forever, and must handle initialization failure, fork, exec, and
thread-count limits. The exiting thread cannot unmap its own active ordinary stack.
Start with correct bounded ownership rather than speculative stack caching.

Add thread-specific keys, generations, and bounded destructor iterations. Do not
hold registry/key locks while invoking user callbacks. Define deletion/reuse and
destructors that repopulate keys. Compiler TLS and pthread key storage are distinct.

Stage 3 acceptance: static and dynamic ELF TLS isolation, errno independence,
creation failure rollback, result preservation, join/detach races, initial-thread
exit behavior, destructor ordering, and repeated create/reclaim without growth.

## Stage 4 fast synchronization and hardware waits

Implemented contracts, measurements and commands are in
[docs/synchronization.md](synchronization.md). The requirements below record the
stage's design. Mutex/condition/once/RW/semaphore APIs, explicit monotonic waits,
bounded hardware helpers, diagnostics, `test-sync`, `benchmark-userspace` and
native-host `test-user-waits` now exist. Realtime waits explicitly return ENOTSUP.
Full-key futex hashing removes systematic 256-byte-stride collisions without
changing the scheduler. MWAITX is validated both natively and inside KVM through
the gated QEMU fork; WAITPKG remains unavailable on this host. Native helper
measurements and complete tunix runtime measurements remain distinct evidence.

Start with normal/error-checking/recursive mutexes, condition variables, and once
initialization. Follow with semaphores and reader/writer locks. Extend header
prototypes/attributes consistently as implementations arrive; reject unsupported
process-shared, robust, or protocol attributes explicitly.

Mutex acquisition/release should use compact acquire/release atomic state and
no syscall when uncontended. Contention records waiter state before sleeping,
rechecks before parking, and wakes only when required. Document linearization
points, memory ordering, and object lifetime. Avoid global locks and unbounded
spinning; single-CPU/oversubscribed cases must promptly release scheduler capacity.

Condition variables require registration/generation accounting coordinated with
mutex release. Specify signal/broadcast, notification-before-sleep, timeout/wake
competition, wraparound, and destruction rules. Reacquire the mutex on every return,
including timeout. Application predicates remain in loops. Native absolute
monotonic waits support retry without deadline drift. A POSIX realtime-default
API requires a real clock contract; do not disguise a monotonic-only extension.

Once initialization needs a fast completed path, one initializer, sleeping
contenders, and a defined policy if the initializer exits before completion.
Cancellation/unwinding is not silently supported. RW locks and semaphores need
explicit starvation, overflow, wake-count, and destruction policies.

### Hardware wait policy

- Add small isolated assembly helpers for MONITORX/MWAITX and UMONITOR/UMWAIT;
  consider TPAUSE where waiting is not tied to one address. Keep capability gates
  outside repeated hot-path detection and retain a diagnostic forced fallback.
- Qualify actual user-mode availability, kernel controls, and virtualization.
  A CPUID bit alone is not a guarantee that an emulated execution path works.
  Respect IA32_UMWAIT_CONTROL, bounded/shallow wait settings, and documented AMD
  operands. Do not substitute privileged MONITOR/MWAIT for user-capable variants.
- Use load -> arm monitor -> acquire recheck -> bounded wait -> recheck. Bound
  each hardware attempt independently; scheduling or an interrupt can destroy
  monitor state and a store can occur while the thread is off-CPU.
- Hardware waiting does not park a scheduler thread or provide memory ordering.
  After the short budget, use futex parking. Preserve IF behavior and never alter
  PKRU rights or CET state to make a helper work.
- Prefer usable modern backends when latency/CPU-cost measurements support them.
  The simple fallback is PAUSE followed by futex. Vendor/model names are not gates.

Stage 4 acceptance: zero syscalls on uncontended paths, no lost wakeups, explicit
bounds on spinning/hardware waiting, correct timeouts/signals, and measured
contention scaling across independent and colliding objects. A fallback pass is
not hardware-wait execution coverage.

## Stage 5 implemented process lifecycle and security contracts

Implementation/audit: `docs/userspace.md#atfork-and-the-libc-lifecycle-audit-stage-5`.
The design and acceptance requirements below are retained for future changes.

CET/PKRU/xstate correctness is required from the first stage-3 change; this stage
provides the full cross-subsystem audit, not permission to defer security fixes.

Implement pthread_atfork and define ordering of user handlers and libc-owned
locks. Audit loader/TLS registry, key tables, atexit state, detached-reaper queues,
and thread registry. The child has only the calling thread: rebuild identity,
completion registration, references, and worker bookkeeping without retaining
locks owned by vanished siblings. Do not promise arbitrary post-fork libc safety
without documenting the supported contract. Exec must still retire blocked
siblings and replace TLS/shadow state atomically.

Audit signal delivery during runtime startup, exit, destructors, joins, and lock
waits. Preserve current handler-entry PKRU=0 and saved-rights restoration. Do not
make general pthread locking async-signal-safe by implication. Alternate signal
stacks and cancellation remain deferred unless explicitly added.

Preserve the full enabled xstate mask: x87/MMX, SSE state/MXCSR, AVX/AVX2, optional
AVX-512 components, and PKRU. Ordinary kernel C++/IRQ chains remain GPR-only;
explicit SIMD handlers retain their full-state policy. Do not add libc context
switching that saves a smaller subset than the kernel contract.

Current backends are XSAVEOPT (preferred), XSAVE, XSAVEC, and diagnostic FXSAVE
with explicit PKRU preservation. XSAVES/XRSTORS is not implemented. If added,
treat it as a separate capability-gated backend with XSS management, dependent
state/layout validation, supervisor-state ownership, AP agreement, and real
round-trip tests. Never alias XSAVES to XSAVEC or silently include CET supervisor
components already managed explicitly by the switch/entry code.

CET requires genuine CALL/RET startup and no return through fabricated frames.
Kernel-managed shadow stack retirement remains independent of ordinary stack/TLS
reclamation. Native setjmp/longjmp are now provided by the Bash libc work; see
`docs/userspace.md` for the validated kernel continuation/signal-retirement contract.
Public coroutine and language exception unwind support remains separate.
PKU keys remain zero for public mappings; no synchronization routine may silently
relax rights. Checked kernel copies currently bypass PKRU through supervisor
aliases while enforcing VM permissions; future compartments need an explicit
copy-authorization policy.

Stage 5 acceptance: multithreaded fork/exec stress, atfork order, no inherited
stale libc lock/worker ownership, signal races, CET negative tests, PKRU isolation,
and live extended-state preservation across all supported backends.

## Stage 6 implemented verification and benchmarking

Implementation/measurement contracts: `docs/synchronization.md#consolidated-diagnostics-and-benchmarks-stage-6`.
`make test-thread-runtime` consolidates the functional matrix. The requirements
below remain the validation contract; optional hardware cannot be claimed when absent.

Testing runs throughout stages 3–5. Stage 6 consolidates coverage and measurements.
`test-pthreads` and `test-sync` alias the full userspace suite.
`benchmark-userspace` now retains raw samples, summary JSON and machine metadata;
`test-user-waits` separately exercises production assembly helpers on the host.
Keep VM targets on the fixed local QEMU build. Stage 6 extends statistical coverage with per-thread execution telemetry,
lifecycle/TLS workloads and xstate configuration metadata in the existing runner.

Correctness coverage should include allocation-failure injection; guarded and
caller-supplied stacks; initial/detached thread teardown; competing join/detach;
key destruction/reuse; static and startup-DSO TLS; errno; poisoned state patterns;
hash collisions; oversubscription; signal/timeout/wake races; generation wraparound;
object destruction; process exit; and multithreaded fork/exec.

Host tests should exercise production pure algorithms and independent invariants,
with ASan/UBSan where applicable. Use real KVM for CPL3, CET, PKRU, SIMD, and wait
instruction behavior. Run at 1, 4 and 16 CPUs within available thread capacity.
Test forced hardware-wait fallback and each actually available hardware backend.
Missing optional hardware is unavailable coverage, not success of the fast path.

Measure uncontended lock/unlock, contended handoff, condition ping-pong, independent
lock throughput, semaphore/RW contention, create/join/detach, TLS access, and
reclamation latency. Record sample counts, warmup, median/tail distributions,
throughput, futex syscalls, unrelated wakeups, context switches, CPU consumption,
and memory/thread high-water marks. Compare PAUSE, immediate parking, MWAITX,
and WAITPKG on capable hardware; also compare xstate backends and state widths.

Use existing logging/format conventions; add opt-in counters/diagnostic controls
with negligible disabled cost. Avoid formatted logging on measured fast paths.
Keep correctness pass/fail independent of noisy timing thresholds. Report host,
CPU flags, QEMU/KVM version, vCPU topology and oversubscription. KVM results are
virtualized hardware measurements; TCG timing is not hardware performance evidence.

## Stage 3 validation record (2026-10-14)

Direct-host validation used QEMU 11.1.2, KVM, `host,migratable=off`, and 1/4/16
vCPUs. This session's host reports an AMD Ryzen 9 5950X with 32 logical CPUs and
Linux 7.2.10-waffle-xanmod1. The guest passed feature-based admission and executed
CET/PKRU tests; model names are not capability gates. This is functional coverage,
not a performance measurement.

- Host tests and public C/C++ header checks passed with ASan/UBSan where configured.
- Production GPR audits passed. Pthread/userspace suites passed at 1, 4 and 16 CPUs,
  through the static-PIE pthread marker and `keytest: ready>`.
- The dynamic executable and DSO use distinct aligned TLS modules; constructors
  and new threads check pristine templates. Static PIE tests include a relocated
  pointer in TLS, which exposed and fixed the old pre-relocation template copy.
- Failure injection covers TLS/stack mapping, guard protection, helper startup,
  and application clone. A newly started helper is retired and reclaimed if the
  application clone fails. Kernel thread-limit exhaustion also recovers storage.
- Join/detach races, stale identities/keys, four-pass destructors, caller stacks,
  guard faults, detached cleanup without later pthread calls, initial-thread
  join/exit/atexit, fork identity preservation and blocked-sibling exec passed.
- XSAVEOPT, forced XSAVE, forced XSAVEC and diagnostic FXSAVE suites passed;
  XSAVEC executed rather than reporting unavailable. Normal/XSAVE/XSAVEC selected
  XCR0=0x207; FXSAVE used explicit PKRU preservation. No new AVX-512 or active-PCID
  coverage is claimed, and userspace hardware-wait instructions remain stage 4.
- `make test-cet`, `make test-keyboard`, and production
  `SELF_TESTS=0 SCHED_DEBUG=0 LOG_LEVEL=0` boot through the ring-3 hello and keyboard
  prompt passed. Logs remain ignored artifacts under `build/stage3-*.log`.

Useful stage-3 commands are `make test-pthreads USER_TEST_CPUS=1` (also 4 or 16),
`make test-xstate`, `make test-cet`, and `make test-keyboard`. Use a separate image
for concurrent runners; `make disk` rewrites its output even when objects are
unchanged. The existing reproduction commands below retain earlier stage-1/2
coverage; the pthread target now also requires static-PIE thread TLS.

## Stage 4 validation record (2026-10-14–15)

- `make test`, C/C++ header checks and production GPR audits passed.
- Synchronization/userspace suites passed on 1, 4 and 16 KVM vCPUs. Added tests
  cover timeout/notification competition, signal retry/interruption, nested once
  abandonment, error-checking/recursive ownership, RW deadlines, condition mutex
  binding, token accounting, and unavailable-backend rejection. A deliberate
  startup UD2 validates probe recovery through the existing CET signal path.
- `make test-cet` and `make test-xstate` passed, including actual forced XSAVEC,
  XSAVE and FXSAVE execution. No new AVX-512 or active-PCID coverage is claimed.
- Production SELF_TESTS=0/SCHED_DEBUG=0/LOG_LEVEL=0 reached ring 3 and keytest.
- `benchmark-userspace` completed at 4 and 16 vCPUs, retaining raw samples and
  metadata under `build/sync-benchmark/results-{4,16}`. Current guest CPUID and
  usable backend masks are both zero; native helper tests separately executed
  MWAITX. WAITPKG is unavailable. Native comparisons and the futex scan reduction
  are recorded in [synchronization.md](synchronization.md).
- Logs remain ignored `build/stage4-*.log` artifacts. Early signal-test failures
  were test bookkeeping errors (an inherited blocked signal and a missing done
  publication); both were corrected before the final passing suites.

## Existing validation and reproduction

The stages-1/2 implementation passed host tests, C/C++ header checks, GPR audits,
1/4/16-vCPU KVM userspace suites, forced XSAVE/XSAVEC/FXSAVE runs, and production
boot. Tests cover futex collision isolation and wake counts, wake/timeout
arbitration, absolute restart deadlines, atomic-store COW/permissions/OOM, CET,
PKRU, and immediate ordinary-stack/TLS release after completion.

One test-development failure reused an existing signal counter and broke a later
signal test. It was corrected with a separate no-op handler, and final suites
passed. There is no known outstanding failure from that run. Build logs are
ignored artifacts and may have been cleaned; do not rely on their presence.

The current CET validation profile used XCR0=0x207 (x87/SSE/AVX/PKRU). AVX-512
execution was validated in an earlier environment, not this profile. Active PCID
still needs capable hardware. XSAVES is not implemented; MWAITX userspace execution was subsequently validated. Capability detection is not a performance result.

```sh
make qemu-build                    # Required after a clean checkout/default clean
make check-tools
make -j4 test disk check-gpr
make test-userspace USER_TEST_CPUS=16
make test-xstate
make test-cet                      # Broader CET negative suite when entry/state changes
python3 tools/smoke.py --disk build/images/tunix.img --cpus 1 --timeout 60 \
  --expect 'tunix: userspace process and IRQ tests passed' \
  --require 'userspace: targeted futex/deadline/retirement tests passed'
make -j4 disk check-gpr BUILD_DIR=build/thread-production \
  SELF_TESTS=0 SCHED_DEBUG=0 LOG_LEVEL=0
python3 tools/smoke.py --disk build/thread-production/images/tunix.img \
  --cpus 4 --timeout 60 --expect 'keytest: ready>' \
  --require 'Hello world from userspace (ring 3)!'
git diff --check
```

`tools/build-qemu.sh` builds GTK/KVM/TCG from the v11.1.2-based `qemu/` submodule,
initializing it if absent and preserving existing checkouts/local patches.
All Makefile VM targets force `build/tools/qemu-build/qemu-system-x86_64`, regardless
of BUILD_DIR or QEMU overrides. Direct Python runners default to that path.
`make clean` with default BUILD_DIR deletes the tool too. Dependencies are in
README.md. Check direct host access to /dev/kvm. Do not run competing builds with
different flags against one BUILD_DIR or rewrite an image while it is running.

## MWAITX VM follow-up (2026-10-15)

The v11.1.2-based `qemu/` submodule now implements host/cpu-pm/KVM-capability-gated
MWAITX passthrough. The build script uses that checkout instead of a tarball.
No KVM patch was needed. Native guest execution, timer scaling, monitored-store
wakeups and low VM-exit rates were validated alongside 1/4/16-vCPU userspace
regressions, fallback gates, production boot and synchronization benchmarks.
Read `docs/synchronization.md` for measurements, limitations and reproduction.
Earlier statements that guest MWAITX was unavailable describe the pre-patch run.
The QEMU change is committed separately before recording the superproject gitlink.

## Files to read first for continuation

| Area | Files |
| --- | --- |
| Public/private runtime contracts | `userspace/include/pthread.h`, `include/tunix/tls.h`, `userspace/libc/thread_internal.hpp` |
| Synchronization and benchmarks | `userspace/libc/sync.cpp`, `userspace/libc/wait.cpp`, `userspace/libc/wait_x86.S`, `userspace/tests/sync.cpp`, `userspace/bench/sync.cpp`, `tools/sync_benchmark.py` |
| Syscall and clone glue | `userspace/libc/syscalls.cpp`, `userspace/libc/entry.S`, `include/tunix/abi.h` |
| Startup TLS and relocations | `userspace/ldso/main.cpp`, `kernel/proc/userspace.cpp`, `userspace/linker.ld` |
| Futex and wait lifetime | `kernel/proc/futex.cpp`, `kernel/proc/wait.cpp`, `kernel/include/kernel/user_deadline.hpp` |
| Retirement and atomic publication | `kernel/proc/userspace.cpp`, `kernel/mm/user_memory.cpp`, `kernel/proc/thread.cpp` |
| Signals and state | `kernel/proc/signals.cpp`, `kernel/arch/x86_64/xstate.cpp`, `kernel/arch/x86_64/context_switch.S`, `kernel/arch/x86_64/exception_entry.S` |
| Existing tests/build | `userspace/init/main.cpp`, `tests/thread_abi_test.cpp`, `mk/userspace.mk`, `mk/tests.mk` |

## Historical continuation prompt (superseded by current AGENTS.md)

> Read AGENTS.md and docs/thread-runtime-handoff.md in /home/timmy/Devel/tunix.
> Stages 1–6 are implemented. Review the working tree, synchronization.md and
> validation records before changing scope. Stage 4 is committed as c6219ed;
> stages 5/6 and the final condition-handoff refinement are also complete.
> Preserve CET, PKRU and the enabled xstate contract. Discuss unresolved choices
> before implementation; do not infer hardware-wait availability from CPUID alone.

## Stages 5/6 validation record (2026-10-15)

- Host ASan/UBSan tests and C/C++ ABI checks passed. Production GPR audits passed.
- Userspace suites passed with native MWAITX at 1/4/16 vCPUs and with the fallback
  at four. Atfork tests exercise reverse/forward ordering, registration during
  callbacks, parent callbacks and errno on real fork resource exhaustion,
  concurrent create/key churn, signal delivery, child thread/atexit/once recovery,
  fork within an initializer and exec with a blocked initializer sibling.
- Real thread/key generation boundaries were tested in isolated children: final
  legal identities work, then exhausted slots remain unavailable. Current-thread
  telemetry is monotonic across sleeping and checks invalid-copy EFAULT behavior.
- The consolidated `make -j4 test-thread-runtime` passed, including forced XSAVE,
  XSAVEC and FXSAVE, CET negative tests and SELF_TESTS=0/SCHED_DEBUG=0/LOG_LEVEL=0
  production boot through ring 3/keytest. See `build/stage6-final-matrix.log`.
- Benchmark runs at 1/4/16 CPUs and four-CPU XSAVE/XSAVEC/FXSAVE each retained 112
  synchronization groups with nine samples, plus 36 lifecycle/TLS samples.
  Results live under `build/stage6-bench/{final-1,final-4,final-16,XSAVE,XSAVEC,FXSAVE}`.
  State widths were 2440 bytes / XCR0=0x207 for XSAVEOPT/XSAVE, 840 / 0x207 for
  XSAVEC, and 576 / 0x3 with explicit PKRU for FXSAVE. Active PCID, AVX-512 and
  WAITPKG remain unavailable current-host coverage. XSAVES remains separate work.
- AUTO hardware waits are confined to condition/semaphore handoffs; parser checks
  reject hardware attempts on AUTO mutex/RW workloads. The first matrix revealed
  condition internal-lock/mutex-reacquisition waits also benefit. The refined
  handoff policy is separately measured under `build/stage6-bench/handoff-*`.
- No host kernel change or scheduler-policy change was made. Scheduled guest time
  is not host CPU residency, and virtual storage high-water is not resident memory.
  Timing variability is reported rather than used to pass correctness tests.

## Event-driven retirement follow-up (2026-10-15)

This section describes the intermediate BSP worker. The later task-scalability
work replaced registry scans with CPU-local intrusive retirement queues and a
separate BSP controller-finalization phase. The wait-profile defaults below are
historical; current launches default to WAITPKG with vanilla QEMU on the N100.

Interactive QEMU wait profiles are committed as `c6a7614`: `make run` enables
native MWAITX passthrough by default; `QEMU_WAIT=waitpkg` exposes host WAITPKG
without MWAITX, and `QEMU_WAIT=none` masks both. Capability/execution checks
remain mandatory; WAITPKG AUTO policy awaits hardware measurements.

The retirement follow-up replaces the BSP maintenance thread's 1 ms polling
sleep with a permanent wait queue and coalesced pending flag. User retirement
notifies only after the idle continuation publishes `State::retired`; it caches
user-task classification beforehand and never accesses the thread afterward.
Maintenance consumes pending before scanning. Notifications during scanning
request another pass; predicate/park serialization closes the final sleep race.
Reparenting and SIGCHLD auto-reap disposition changes request scans too. There
is no fallback polling timer. BSP creator ownership, bounded registry scans,
shadow-stack reclamation, clear-child-TID ordering and scheduler policy remain
unchanged. No deferred task pointer or allocation is added to notification.

Regression coverage alternates immediate detached exits with 12-thread exit
bursts after an idle interval, and changes SIGCHLD ignore/NOCLDWAIT policy during
child exit or after allowing zombie publication. Existing fork/exec, futex,
shadow-stack, initial-thread exit and capacity-recovery tests remain applicable.

Fresh sequential KVM comparisons use the same patched QEMU, host CPU model with
migration disabled, native waits enabled, and nine measured samples per case.
The retained pre-change image is `build/stage6-bench/images/tunix.img`; the new
PERF_TESTS image is `build/retirement-perf/images/tunix.img`. Raw samples, image
hashes and metadata are in `build/retirement-{before,after}-{1,4,16}/`.

| vCPUs | Create/join median us/op before → after | Median sampled p99 us before → after | Detached final observation us before → after |
| --- | --- | --- | --- |
| 1 | 1080.73 → 66.08 | 1086.96 → 68.77 | 803.83 → 0.83 |
| 4 | 1140.16 → 309.23 | 1197.03 → 330.22 | 984.28 → 327.18 |
| 16 | 1401.74 → 818.89 | 1410.11 → 847.48 | 1358.60 → 521.27 |

Detached batch ns/op is not uniformly improved: medians in us/op changed from
56.66 to 60.67 (1 CPU), 235.10 to 267.00 (4), and 636.81 to 643.65 (16).
Immediate cleanup competes with creation; do not describe this as a universal
throughput gain. Final observation measures the time after creation until the
benchmark observes its mapping baseline, not each thread's exact exit-to-free
latency. Poll granularity and cleanup completed during creation affect it.
Four-CPU AUTO condition/semaphore controls were 2143/434 ns before and 2091/451 ns
after; compiler/key TLS stayed about 0.4/2.2 ns. These are VM observations, not
bare-metal guarantees or proof of host CPU/energy savings. Maintenance no longer
arms a periodic timer by construction; no new scan/wakeup counters were added.
Scheduler policy and the cost of actual VM/shadow-stack cleanup remain unchanged.

Validation: `make -j4 test-thread-runtime BUILD_DIR=build/retirement-matrix`
passed (host sanitizer/ABI tests, 1/4/16-CPU native-wait userspace suites, forced
XSAVE/XSAVEC/FXSAVE, CET negative tests, production ring-3/keytest boot and GPR
audits). Log: `build/retirement-matrix.log`. Forced-backend tests also exercise
the non-native-wait launch path. All runs use the event-driven implementation
with no polling fallback. Formatting and `git diff --check` passed. The earlier
four-CPU focused run is retained in `build/retirement-check-4.log`.
