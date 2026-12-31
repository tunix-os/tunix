# Pthreads and fork lifecycle

## Thread runtime

`<pthread.h>` implements create/self/equal/exit/join/detach, stack/guard/detach
attributes, thread-specific keys and pthread_sigmask. Supported operations follow
POSIX semantics; errors are returned directly without changing errno. The opaque
layouts follow `TUNIX_PTHREAD_ABI_VERSION` in `<pthread.h>`. Public
synchronization and ordered atfork handlers are implemented.
See [synchronization contracts and benchmarks](synchronization.md).

`pthread_getattr_np(thread, &attributes)` snapshots a live thread. Read the
usable interval with `pthread_attr_getstack`, then destroy the attributes.
For a pthread the interval excludes its guard. For the main thread it includes
possible growth up to the current resource limit or nearest conflicting mapping.
The result does not reserve future growth. See [stack policy](process-address-space.md#userspace-stack-policy).

### Private wait words

Libraries with their own atomic synchronization primitives can use
`<tunix/sync.h>` to share the [pthread wait policy](synchronization.md).
Keep the aligned 32-bit word mapped at the same process-private address
until the last wait and wake have returned.

| Caller | Operation |
| --- | --- |
| Waiter | Load the predicate with acquire ordering. If it still requires waiting, call `tunix_wait32` with the observed value and either an absolute `CLOCK_MONOTONIC` deadline or a null pointer. |
| Wait strategy | Use `TUNIX_WAIT_LOCK` for acquisition or `TUNIX_WAIT_EVENT` for a notification or counter. The runtime tries a short local wait before futex enrollment checks the word again. |
| After return | Recheck the predicate on wake, `EAGAIN` or `EINTR`. Reuse the original deadline. Errors including `ETIMEDOUT` are positive return values. This call does not cancel a thread. |
| Publisher | Store the new value with release ordering before `tunix_wake32`. Pass the desired count or `INT_MAX` for broadcast. A negative result sets errno. The count includes only parked waiters. |

The word signals a possible change. It does not assign ownership. A wider
atomic using its low word for notification must still perform its state
transitions on the full value. [Qt](qt6.md) uses this pattern for QMutex.

For callers that already have their own blocking path, `tunix_monitor32`
attempts a single bounded MWAITX or WAITPKG wait. Use a live, aligned word
in coherent write-back memory. Never monitor MMIO. A return of one means
the hardware path ran. Zero skips the wait. In both cases recheck the
predicate and retain the usual race-free sleep or interrupt path.

### TLS and thread registration

Static executables, static PIE and the startup dynamic graph use native auxv
tag `0x54550001` for the versioned TLS descriptor. For larger module sets the
interpreter emits a sized descriptor. Each record carries initialized and
zero-fill sizes, power-of-two alignment, a module ID and a variant-II negative
thread-pointer offset.

| When | TLS initialization |
| --- | --- |
| After relocation, before constructors | Copy initializer bytes into immutable template storage. Register the initial thread with libc before dynamic constructors use pthread APIs. |
| On pthread creation | Copy fresh startup templates and zero `.tbss`. The loader's `__tls_get_addr` uses the same immutable layout. |
| On runtime module load | Use separate per-thread dynamic blocks. Startup offsets stay valid. See [runtime loading](runtime-loader.md). |

Startup releases the initial bootstrap TLS mapping and the interpreter's
superseded bootstrap descriptor.

Managed threads expose the exec-time stack guard at FS:0x28 for x86-64 SDK
binaries and in `__stack_chk_guard` for native GCC. Fork inherits the guard
so protected frames can return in the child.
The FS:0 self / FS:8 errno prefix remains valid for raw clone. The reserved prefix
word is a registry-slot hint; libc validates the slot against FS:0 before reading
any full TCB fields. pthread_self and get/setspecific require no registry lock or
syscall.

A raw-clone prefix is not automatically enrolled in the pthread runtime:
pthread_self returns zero and pthread_create returns ENOSYS there. Raw clone
continues to support its existing errno/TLS contract. Raw-clone threads do not
participate in libc's application-thread count; applications mixing both APIs
must coordinate process lifetime themselves rather than relying on raw threads
to keep a process alive after its last pthread exits.

Thread identities encode a 20-bit registry slot and 44-bit generation, independently
of kernel TIDs (pthread ABI version 2). Registry pages hold 256 slots and are
allocated lazily; a two-level free-page bitmap bounds allocation searches. Pages
remain mapped until process exit to preserve generations and lockless self lookup.
The kernel admission budget, reserved share and existing workers impose a lower
live-thread limit. Exhausted
generations retire their slot rather than wrapping.

### Stack size and guards

Libc samples the finite
`RLIMIT_STACK` soft limit at program startup for default pthread stack size
(normally 8 MiB); an unlimited startup limit selects 2 MiB. The minimum is
16 KiB. Later limit changes do not resize existing pthreads or change that
startup default; `pthread_attr_setstacksize` selects an explicit extent.
These fixed virtual extents are demand-paged, with a 4-KiB low guard by default.

Guards are rounded up to pages and
are additional to usable stack size. Caller stacks need 16-byte base alignment;
the caller owns their lifetime and protection, and guardsize is ignored for them.
The loader-owned initial ordinary stack stays mapped for process lifetime; its
runtime TLS can be reclaimed after retirement like other thread TLS.

Lifecycle is preparing -> running -> exiting -> exited -> reclaimed. Creator
references protect children that finish before pthread_create returns. Join and
detach claim one reclamation owner under a short registry lock; reclamation also
requires an acquire load of the kernel's zero completion word. Join retries
interruption and never reports EINTR. Self-join returns EDEADLK, an existing
join/detach claim returns EINVAL, and an absent/stale identity returns ESRCH.
These diagnostics do not make concurrent destruction or stale handles portable
POSIX usage. General join-cycle detection remains unsupported.

### Cancellation and cleanup

`pthread_cancel` targets a live thread in the same process by its exact kernel
identity. Deferred checkpoints and state changes use the current libc TCB.
Interruptible syscall wrappers mark their entry so a request can wake an already
parked thread. The marker survives `SA_RESTART`; successful results and short
I/O retain their normal meaning. Condition waits remove their waiter and
reacquire the mutex before running cleanup. Cancelled joins relinquish their
claim, and temporary signal masks are restored before cleanup. The cleanup
stack runs in last-in-first-out order before thread-specific destructors.

Deferred points include explicit tests, join, condition and semaphore waits,
signal waits, sleeps, child waits, polling, message queues and native descriptor
I/O. Libc defers cancellation through stdio bookkeeping, spawn transactions and
admitted adapter callbacks. Direct I/O can check before dispatch and make a
cancellable syscall after an explicit no-effect fallback. A committed shared
request completes under its original protocol. Cleanup frames implement the C
pthread cleanup contract. C++ automatic objects require ordinary scope exit.

`PTHREAD_CANCEL_ASYNCHRONOUS` arms the current task's cancellation entry.
A sibling request kicks a running target or wakes an interruptible park.
The return-to-userspace gate redirects execution once to libc, whose trampoline
preserves the interrupted red zone and uses a normal CET call. Cancellation
then runs the ordinary cleanup and thread-specific destructors. The default
deferred path makes no mode-registration syscall. Libc suspends asynchronous
delivery through its guarded transactions, and committed exec clears the entry.
Application code should use asynchronous mode only around async-cancel-safe
operations, including `pthread_cancel` and the two cancellation setters.

### Thread reaping and thread-specific data

One internal thread, started on the first successful worker initialization,
reclaims detached threads without requiring subsequent pthread calls. It waits
on a pending bit and on kernel completion, never unmaps an active stack, and does
not own application lifetime. Its bounded stack/TLS remain until process teardown
(or are discarded in a fork child). If helper startup succeeds but the following
application clone fails, the creator stops the new helper, waits for its kernel
retirement, and rolls back its storage too. Failed creation removes its registry
entry and all newly allocated stack/TLS storage. The last application
pthread_exit runs process atexit handlers via exit(0); returning from main retains
normal process-wide exit behavior. This is distinct from ordinary thread exit.

There are 1,024 keys, matching [glibc on Linux](https://github.com/bminor/glibc/blob/master/sysdeps/unix/sysv/linux/bits/local_lim.h).
Each thread has inline storage for its first 32 keys and allocates higher banks
on the first non-null write. Keys use generation checks and four destructor passes. Each value
is cleared before its destructor runs; callbacks may repopulate it. Deleting a
key invokes no destructor, and reusing its slot cannot expose old values. No
registry/key lock spans callbacks; destructor ordering across keys is unspecified.
Compiler TLS and key values are separate facilities. The runtime loader
coordinates C++ TLS destructors with module retirement.

A sleeping lifecycle transaction lock coordinates mapping publication/reclamation
with libc fork. Ordinary registry scopes cover metadata only; fork freezes both
locks across its snapshot. The child preserves the caller's pthread identity,
TLS and key values, removes vanished runtime mappings, re-registers completion,
and resets helper/lock bookkeeping. Exec replaces this state with the new image.
Libc also coordinates atexit/atfork state and repairs unfinished once
initializers owned by vanished threads. Pthread lifecycle calls and this fork
wrapper are not async-signal-safe. See [process and thread interfaces](process-lifecycle.md#process-and-thread-interfaces)
for scheduling attributes and the mutex priority protocols.

### Robust mutex recovery

Ordinary robust mutexes support private storage and process-shared SHM. A thread
registers its owner identity and held-list head on first use. Warm uncontended
lock and unlock run in userspace. The protected unlock helper lets the kernel recognize
a committed unlock interrupted before the thread clears its pending marker.
Contended release uses a checked syscall that retains the futex key across
handoff. Contenders reuse the qualified short-wait and futex policy.

Task retirement and committed exec abandon recorded locks before releasing the
old address space or publishing completion. The next locker receives
`EOWNERDEAD` with the mutex held. It can repair the protected data and call
`pthread_mutex_consistent`. Unlocking before repair makes subsequent acquisitions
return `ENOTRECOVERABLE`. Fork through libc starts a fresh registration in the
child. Raw fork bypasses this libc state repair, as with other pthread state.

Creation blocks supported signals until the child has a complete TCB, then
restores the creator's mask. Genuine CALL/RET startup preserves CET, with kernel
ownership of independent shadow stacks and retirement. Clone inherits the FP
control environment and PKRU; scheduling retains the full enabled xstate mask.

### Futex keys and wake ordering

Futexes use 64 cache-line-aligned buckets keyed by address space and virtual
address, with FIFO insertion and constant-time removal. Each stack-owned waiter
has a private parking queue. A wake notifies only matching waiters, never every
sleeper in a colliding bucket. Bucket ownership pins each queue through wake;
lock order is bucket -> queue -> thread -> run queue. Wait predicates and timer
callbacks never acquire the bucket lock. Registration before the nonfaulting
value recheck closes the store/wake/enqueue race. Signal notifications visit only
waiters whose thread has a pending interrupt request.

Completion is arbitrated under the bucket lock: a notification claimed before
removal wins over concurrent timeout/interruption, so a counted wake is not lost
to a timeout return. Timer callbacks drain before the private queue leaves scope.
Unmap/reuse requires application lifetime coordination; the kernel does not infer
object lifetime from a recycled virtual address. Non-PRIVATE waits on shared backing instead
retain the shared object and
byte offset; nonshared backing still uses Space/VA identity. See [IPC](ipc.md)
for shared-key lifetime and resize exclusions.

`TU_FUTEX_WAIT_MONOTONIC` is a native operation (256, optionally PRIVATE). Its
required timespec is an absolute CLOCK_MONOTONIC deadline; relative WAIT remains
available. Invalid/overflowing durations and the internal untimed sentinel are
rejected. Value mismatch returns EAGAIN before timeout handling. Automatic signal
restart preserves absolute deadlines; legacy relative waits can restart their
relative interval. No CLOCK_REALTIME behavior is implied.

### Wait backends and qualification

`tunix_wait_capabilities` returns the all-CPU CPUID intersection. Libc also supplies
versioned topology/TSC information, CPL3 execution qualification, bounded
MONITORX/MWAITX and UMONITOR/UMWAIT helpers, and PAUSE/futex fallback. See
[synchronization](synchronization.md) for selection, OS controls, benchmark evidence
and optional hardware coverage limits.

Host tests compile the public ABI as C and C++ and check deadline overflow edges.
The userspace suite exercises hash collisions, wake-one counts, wake/timeout
arbitration, signal interruption/restart deadlines, and immediate stack/TLS
reclamation after completion. VM boot tests cover atomic-store COW, allocation
failure, alignment, permission and shadow-stack rejection. Current AUTO selects qualified
MWAITX, then WAITPKG, with bounded PAUSE/futex
fallback. WAITPKG mutex/RW acquisition uses the measured PAUSE exception; one
CPU skips brief waits. See [synchronization](synchronization.md) for execution
gates.

`make test-pthreads` and `make test-sync` alias the complete userspace suite and require
the pthread and static-PIE markers before the keyboard prompt. Tests include
aligned initialized/zero TLS, errno, full-width
results, creator isolation, bounded destructors, stale keys/identities, guarded
and caller-owned stacks, create failure injection, join/detach competition,
autonomous detached reclamation, capacity exhaustion/recovery, initial-thread
join/exit/atexit, fork and exec.

Dynamic constructors create and join threads;
the dynamic executable and DSO use separate aligned modules, and keytest checks
static PIE thread TLS (including relocated pointers) before its ready prompt in
self-test builds.
Test-only accounting checks that runtime mapping bytes return to baseline; it
is not a hardware performance benchmark or a general allocator telemetry API.

## Atfork and libc lifecycle

`pthread_atfork` allocates registrations on demand and returns ENOMEM on
allocation failure without changing errno. Prepare handlers run in reverse registration order;
parent/child handlers run in registration order. Parent handlers also run when
fork fails, and fork returns the original syscall error after callbacks. A fork
snapshots registrations before invoking callbacks; registration from a callback
is allowed and takes effect on subsequent forks. Handlers run with the caller's
signal mask and with no libc-owned locks held.

After user prepare handlers, fork blocks supported signals and acquires locks in
this order: lifecycle transactions, thread/key registry, active once frames,
named-semaphore mapping cache, environment, stdio registry/streams, allocator, atexit table,
atfork registrations. The child releases/rebuilds all internal
ownership before restoring the mask and running child handlers. Once frames on
vanished sibling stacks are reset before those stacks/TLS mappings are reclaimed;
frames belonging to the caller survive, including fork from inside an initializer.
Completed once objects retain their acquire/release publication. The active-frame
list is touched only during initialization/abandonment/fork, not on completed calls.
There is no wrapping fork-generation counter or indefinitely growing allocation.

Initial TLS templates are fixed at startup; runtime module TLS and loader-graph
fork repair follow the [loader contracts](runtime-loader.md). Key-table and
reaper metadata are protected by the lifecycle locks. Atexit callbacks are popped
under their table lock but run outside it, as do key destructors and once
initializers. Signal dispositions/masks reside in the kernel; synchronization
wait policy is immutable apart from explicit diagnostic overrides.

Directory
streams have caller-owned buffers and no global libc registry; users serialize
access to a shared directory stream. Buffered stdio has a registry and per-stream
locks; fork quiesces streams before the allocator and resets inherited wait
state in the child.

The TZif cache protects snapshot publication and conversion
with a short lock. Loading runs outside that lock.

The general
allocator uses adapted musl mallocng with native mmap and a PAUSE/futex lock;
fork acquires that lock and resets its inherited wait state in the child before
application callbacks. Atomic free publication and allocation-slot initialization
follow the upstream allocator contract; in-flight sibling allocations can become
unreachable in the child, as with ordinary multithreaded fork.

This is an audit of the implemented libc, not arbitrary post-fork application
safety. Application mutexes/conditions/semaphores are not globally registered or
repaired. Quiesce them with atfork handlers or exec before reusing state owned by
vanished threads. Portable code still follows POSIX's post-multithreaded-fork
async-signal-safe restrictions.

Tunix tests its stronger internal recovery with
child thread creation, key/atexit use and once recovery, without promising that
all application library calls are safe. Fork/pthread locking in a signal handler,
callback longjmp/unwinding/cancellation and dynamic unloading
of registered callbacks remain unsupported. New libc lock domains must join
the documented fork ordering and recovery audit.
CET, PKRU, signal-entry rights and the full enabled xstate mask are unchanged.

## Deferred userspace threading-library work

Current wait policy and validation are in [synchronization](synchronization.md).

Futex requeue remains future work. New libc state with locks must participate
in the fork transaction and child repair.
