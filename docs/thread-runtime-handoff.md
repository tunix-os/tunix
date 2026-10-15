# Pthread runtime handoff and remaining implementation plan

This is the continuation point for tunix's userspace threading, TLS, and fast
synchronization work. Stages 1 and 2 are implemented and committed as `e2eee62`.
Stages 3 through 6 below are agreed plans, not implemented features. The user
explicitly requested a pause after stages 1 and 2; a new session should read this
handoff and wait for, or follow, the user's next implementation instruction.

Read `AGENTS.md`, `README.md`, `docs/design.md`, `docs/userspace.md`, and the relevant
source before editing. Source and Makefiles determine behavior. This handoff is
stored in Git so continuation does not depend on account-specific chat history.

## Objectives and settled decisions

- Build a clean, scalable, performant native pthread runtime over 1:1 kernel
  threads. Keep the kernel's FIFO/round-robin scheduling policy simple.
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
- Current limits are 16 CPUs, 64 total kernel/user threads, and 32 public
  processes. Account for kernel workers and any libc reaper when stress testing.

## Recent implementation history

| Commit | Result |
| --- | --- |
| `c5c1cfd` | Concurrent demand-paged VM, KPTI, native PIE and startup dynamic linking |
| `700ccfb` | Kernel/user CET shadow stacks, PKRU preservation, mandatory INVPCID/CET/PKU, local QEMU 11.1.2 build |
| `e2eee62` | Pthread/TCB declarations, targeted futex queues, monotonic deadlines, atomic retirement completion, wait capability query |

Earlier completed foundations include SMP preemptive kernel/user scheduling,
APIC interrupts/timers, IRQ workers, waits/mutexes/joins, physical and virtual
allocation, COW fork, clone, exec/exit/wait, basic signals, VFS/devfs, and PS/2
terminal input. Generic IPC, persistent filesystems, and a shell remain separate
future work. The earlier five VM/isolation/loader areas have implemented initial
contracts, with limits recorded in `docs/userspace.md`.

## Stage 1 implemented ABI and lifetime foundations

`userspace/include/pthread.h` reserves native version-1 opaque types, static
initializers, attributes, lifecycle/key APIs, and core mutex/condition declarations.
This does not yet define pthread_create/join/exit or synchronization functions.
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
are definitions for the future implementation, not active runtime machinery.

On thread exit, BSP maintenance now publishes clear-child-TID only after the
thread has left its stack/root, kernel thread storage is reaped, and its protected
user shadow mapping is released. Publication uses an aligned atomic release
store. A future joiner must acquire-load zero and independently own reclamation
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
application lifetime coordination. Shared-backing futex keys are not implemented.

The ABI adds TU_CLOCK_GETTIME and CLOCK_MONOTONIC, plus native futex operation
TU_FUTEX_WAIT_MONOTONIC (256, optionally ORed with PRIVATE). It requires an absolute
monotonic timespec. Legacy WAIT retains relative timeout semantics. Invalid or
overflowing timespecs and the internal UINT64_MAX untimed sentinel are rejected.
Mismatch returns EAGAIN before timeout handling. Absolute deadlines survive
SA_RESTART; repeated relative restarts can extend an interval. CLOCK_REALTIME
is not implemented and must not be silently emulated with monotonic timestamps.

`tunix_wait_capabilities`, through TU_ARCH_WAIT_CAPS, returns the intersection of
MWAITX and WAITPKG CPUID bits across all online CPUs. CPU hotplug is unsupported.
The query is hardware enumeration only: no libc hardware-wait backend, execution
qualification, dispatch preference, or performance claim is implemented yet.

## Stage 3 implement reusable TLS and pthread lifecycle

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

## Stage 4 implement fast synchronization and hardware waits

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

## Stage 5 integrate process lifecycle and security contracts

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
reclamation. Public coroutine/setjmp/longjmp/unwind support remains separate.
PKU keys remain zero for public mappings; no synchronization routine may silently
relax rights. Checked kernel copies currently bypass PKRU through supervisor
aliases while enforcing VM permissions; future compartments need an explicit
copy-authorization policy.

Stage 5 acceptance: multithreaded fork/exec stress, atfork order, no inherited
stale libc lock/worker ownership, signal races, CET negative tests, PKRU isolation,
and live extended-state preservation across all supported backends.

## Stage 6 verification and benchmarking

Testing runs throughout stages 3–5. Stage 6 consolidates coverage and measurements.
Add `test-pthreads`, `test-sync`, and `benchmark-userspace` targets; these names are
planned and do not exist yet. Keep them on the fixed local QEMU build.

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
still needs capable hardware. XSAVES and userspace hardware-wait execution have
not been validated or implemented. Capability detection is not a performance result.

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

`tools/build-qemu.sh` downloads/checksums QEMU 11.1.2 and builds GTK/KVM/TCG.
All Makefile VM targets force `build/tools/qemu-build/qemu-system-x86_64`, regardless
of BUILD_DIR or QEMU overrides. Direct Python runners default to that path.
`make clean` with default BUILD_DIR deletes the tool too. Dependencies are in
README.md. Check direct host access to /dev/kvm. Do not run competing builds with
different flags against one BUILD_DIR or rewrite an image while it is running.

## Files to read first for continuation

| Area | Files |
| --- | --- |
| Public/private runtime contracts | `userspace/include/pthread.h`, `include/tunix/tls.h`, `userspace/libc/thread_internal.hpp` |
| Syscall and clone glue | `userspace/libc/syscalls.cpp`, `userspace/libc/entry.S`, `include/tunix/abi.h` |
| Startup TLS and relocations | `userspace/ldso/main.cpp`, `kernel/proc/userspace.cpp`, `userspace/linker.ld` |
| Futex and wait lifetime | `kernel/proc/futex.cpp`, `kernel/proc/wait.cpp`, `kernel/include/kernel/user_deadline.hpp` |
| Retirement and atomic publication | `kernel/proc/userspace.cpp`, `kernel/mm/user_memory.cpp`, `kernel/proc/thread.cpp` |
| Signals and state | `kernel/proc/signals.cpp`, `kernel/arch/x86_64/xstate.cpp`, `kernel/arch/x86_64/context_switch.S`, `kernel/arch/x86_64/exception_entry.S` |
| Existing tests/build | `userspace/init/main.cpp`, `tests/thread_abi_test.cpp`, `mk/userspace.mk`, `mk/tests.mk` |

## Suggested prompt for the next session

> Read AGENTS.md and docs/thread-runtime-handoff.md in /home/timmy/Devel/tunix.
> Stages 1 and 2 of pthread/TLS/synchronization are committed as e2eee62.
> Review the current tree, then begin stage 3: reusable ELF TLS and pthread
> lifecycle. Preserve CET, PKRU and all enabled xstate, follow the documented
> ownership contracts, and test incrementally. Do not assume declarations are
> implemented. Hardware-assisted synchronization selection belongs to stage 4.
