# Userspace, processes, signals, and driver interrupts

Tunix boots static ELF64 programs in ring 3. Init is userspace PID 1 and adopts
orphaned children. The kernel ownership process is ID 0; internal kernel-thread
and ownership-group IDs are separate from the public userspace PID/TID namespace.
Public IDs are positive signed 32-bit values and are never recycled during a boot.
The existing FIFO scheduler serves both kernel and user threads.

## Build and boot

```sh
make userspace
make disk
make run
make test-userspace
make test-userspace USER_TEST_CPUS=16
make test-userspace USER_TEST_ACCEL=tcg USER_TEST_CPU=EPYC USER_TEST_CPUS=4
```

`mk/userspace.mk` builds freestanding libc/startup, `/bin/init`, `/bin/child`,
and `/bin/keytest`.
The kernel embeds their ELF bytes in read-only storage. GRUB loads the kernel
and these payloads from the existing raw-sector image; no filesystem, mount,
partition table, or host disk installation is involved. The executable catalog
uses the immutable embedded filesystem backend. `execve` resolves bundled
executables through the kernel VFS, including relative paths. `/bin/keytest` is also bundled. Persistent filesystems, the shell
and general IPC remain future work.

`SELF_TESTS=1` includes the userspace regression program. `SELF_TESTS=0` builds
a small init that prints on VGA/serial, launches `/bin/keytest`, and reaps adopted
children. Init remains alive; its termination is a fatal system error.
Descriptors 0–2 open `/dev/console`; stdin now reads PS/2 terminal input.
[VFS and keyboard design](vfs.md) documents shared open-file descriptions,
devfs, pathname resolution, terminal controls, testing and remaining limits.

## Entry, memory, and ownership

Each address space owns its lower-half PML4 branches and borrows the supervisor
half. Dynamic kernel PML4 branches are allocated before private roots exist and
are never pruned, so subsequent kernel mappings remain visible in every process.
VGA uses a supervisor high-half alias. User virtual addresses start at 64 KiB;
kernel addresses, holes, and permission violations are rejected by checked copies.

User reservations are now explicit half-open regions in an intrusive AVL index.
Subtree gap summaries let mmap skip fragmented ranges without walking their page
tables; unmap visits reserved extents and skips holes. Regions record permissions,
a backing-origin reference and byte offset. Partial unmap/protect reserve up to
two split nodes before mutation; OOM leaves the old region map intact. Compatible
slices coalesce after protection changes. Fork copies region metadata and retains
origins before copying COW leaves. A generation counts committed topology and
permission edits.

This is the eager VM foundation: anonymous origins describe zero-fill semantics,
while resident frames still belong to PTE/frame references. One sleeping mutex
still serializes each space's transactions and checked copies. Concurrent region
readers, fine-grained page-table locks, pinned copy windows and demand population
are subsequent steps, not implemented claims. Mapping failures reclaim region
metadata; partial unmap can return ENOMEM if split preparation fails. Empty
ancestor tables remain until address-space exit for the existing futex-read
lifetime protocol.

SYSCALL uses RAX for the operation and RDI/RSI/RDX/R10/R8/R9 for arguments.
RCX/R11 are clobbered. Tunix defines its own ABI in `include/tunix/abi.h`; familiar
Linux numbers/registers do not imply Linux binary compatibility. Kernel errors
are negative errno; libc returns -1 and sets errno in the calling thread's TLS.
Bootstrap TLS contains a self pointer at offset 0 and errno at offset 8.

Entry switches to a trusted kernel stack before C++. Interrupt entry establishes
CPU-local GS; paranoid IST entry uses the kernel-programmed RDTSCP CPU index and
compares the actual GS base with the expected CPU pointer. User GS may be any
canonical value, including a negative address. A software IST probe exercises
the kernel-CS/user-GS transition window. Real NMI/MCE and kernel faults remain
fatal; user exceptions on ordinary stacks become process signals.

Returns initially use IRETQ. Signal contexts cannot import privileged selectors,
IOPL, NT, or VM flags. User RIP must be executable; ordinary user pages obey W^X.
Anonymous `mmap`, `munmap`, and `mprotect`, including PROT_NONE, are supported.
The loader checks ELF sizes, ranges, alignment, segment permissions, and entry.
Only static ET_EXEC is supported; interpreters, dynamic linking, PT_TLS and ASLR
are deferred. Initial stacks supply argc, argv, envp, AT_PAGESZ and AT_ENTRY.
Argument/environment storage is limited to 8192 bytes and 64 combined strings.

Fork shares reference-counted data frames and marks writable leaves COW in both
roots. The child is published only after the parent's writable translations drain.
A write fault copies shared storage; an exclusively owned COW page simply regains
write permission. OOM during preparation rolls back references/tables. Checked
kernel writes resolve COW as well. Unmapping retires up to 32 frames per acknowledged
invalidation batch. Empty user page-table ancestors stay allocated until space exit.

Each space tracks CPUs that may use its root. Entry publishes membership before
the flushing CR3 load; leaving clears membership after loading the kernel root.
A CPU entering after a shootdown's mask snapshot cannot reuse old translations.
User invalidations target that mask; shared kernel changes still broadcast to all
online CPUs. All roots currently use PCID 0 with flushing CR3 loads. PCID allocation
and reuse are deferred, and correctness does not require hardware PCID support.

Ordinary kernel and IRQ code stays GPR-only. Switches eagerly preserve full
enabled extended state and TLS, including AVX-512 when available. Exec restores
the initial FP environment. The FXSAVE diagnostic build also disables compiler
AVX in userspace and tests the available SSE state instead.

## Process and thread interfaces

| Interface | Contract |
| --- | --- |
| `getpid`, `getppid`, `gettid` | Process identity, current parent, and unique thread identity |
| `fork` | Separate COW space; parent receives PID, child receives zero; only calling thread survives |
| `clone` | Supported resource-sharing subset; new stack and optional TLS/TID stores |
| `_exit`, `_Exit`, `exit` | Process-wide termination; `exit` invokes registered atexit callbacks first |
| Raw thread exit | Ends only the calling thread; final thread exit ends the process |
| `wait`, `waitpid` | Child/group selectors, WNOHANG, WUNTRACED, WCONTINUED, status decoding, one reaper |
| `execve` | Prepare replacement before commit, retire siblings, reset caught handlers/FP state, close CLOEXEC descriptors |
| `getpgrp`, `getpgid`, `setpgid` | Basic process-group membership and wait/kill selection |
| `futex` | WAIT/WAKE, optional private flag, relative timeout, atomic check/enqueue handshake |
| `nanosleep`, `sched_yield` | Interruptible sleep with remaining time; explicit scheduling yield |
| `read`, `write`, `close`, `dup`, `dup2`, `fcntl` | Bootstrap console descriptors; F_GETFD/F_SETFD/CLOEXEC |

Clone accepts CLONE_VM, CLONE_FILES, CLONE_SIGHAND, CLONE_THREAD, CLONE_SETTLS,
PARENT_SETTID, CHILD_SETTID, and CHILD_CLEARTID. Thread creation requires VM and
SIGHAND sharing and exit signal 0. Separate-process clone requires SIGCHLD and
does not accept SIGHAND sharing. Other flags/combinations are rejected. Active
signal frames propagate through fork, but not onto a new shared-VM thread stack.
Clear-child-TID stores zero and wakes futex joiners before thread exit. Threads
are not individually waitpid children. Full pthread lifecycle/cancellation,
vfork, namespaces, sessions, and terminal job control are deferred.

Kernel creator references of userspace tasks belong to the BSP maintenance
thread. Exit marks execution dead; only the idle continuation publishes retirement
after leaving the active stack and root. Maintenance then reaps thread storage,
releases IRQ ownership and address-space references, reparents children, and
publishes a zombie or automatically discards its status. Waiters claim status
before copyout; EFAULT releases the claim without consuming it. Temporary lookup
pins keep removed process objects alive for existing observers.

Fork/clone/exec serialize image preparation. A sibling waiting for that mutex
checks termination, allowing competing execs and process-wide exit to retire it.
Exec unshares CLONE_FILES before CLOEXEC processing and a nonleader becomes the
public group leader. Spinlocks cover only metadata; allocation, blocking copies,
root retirement and RPCs occur outside them.

Current capacity remains 16 CPUs, 64 total kernel/user threads and 32 dynamic
kernel ownership groups, with at most 32 public processes. These are explicit
bring-up limits rather than a claim of unlimited scalability.

## Signals and POSIX scope

The implemented process interfaces follow POSIX semantics where their supporting
resources exist. This is a POSIX-oriented subset, not a complete conforming OS.
`clone`, `gettid`, futex and device IRQ operations are extensions.

Ordinary signals 1..31 have process-wide dispositions and per-thread masks.
Process-directed pending signals coalesce and are delivered to an eligible thread;
thread-directed/synchronous signals have separate pending state. Explicit SIG_IGN
discards pending signals. Default-ignore signals remain pending while blocked.
SIGKILL/SIGSTOP cannot be caught, ignored or blocked; SIGCONT resumes even when
blocked. SIGCHLD default behavior preserves wait status, while explicit SIG_IGN
and SA_NOCLDWAIT discard it. Stop and continue events have separate wait reporting.

Libc supplies sigaction, sigprocmask, pthread_sigmask, sigpending, sigsuspend,
pause, signal, raise, kill, tgkill and signal-set helpers. SA_SIGINFO, SA_RESTART,
SA_NODEFER, SA_RESETHAND, SA_NOCLDSTOP and SA_NOCLDWAIT are supported. Restart
currently covers waitpid, futex, irq_wait and terminal read; nanosleep returns EINTR/remainder.
Sigsuspend restores the original mask after its handler. Signal entry preserves
the SysV red zone and uses a validated restorer trampoline.

Signal handlers may modify the exposed GPR context. Interrupted SIMD state is
saved in a protected kernel image and restored on sigreturn, avoiding untrusted
XRSTOR encodings. Four nested handler frames are supported; exceeding this limit
terminates the process with SIGSEGV. Alternate signal stacks, realtime queues,
sigwait/sigtimedwait, editable SIMD ucontext and core files are deferred.
Controlling-terminal sessions and orphaned process-group job-control rules remain
future work; the initial terminal does not generate foreground-group signals.

Design references: [POSIX fork](https://pubs.opengroup.org/onlinepubs/9799919799/functions/fork.html),
[termination](https://pubs.opengroup.org/onlinepubs/9799919799/functions/_exit.html),
[signal concepts](https://pubs.opengroup.org/onlinepubs/9799919799/functions/V2_chap02.html),
[sigaction](https://pubs.opengroup.org/onlinepubs/9799919799/functions/sigaction.html),
and [Linux clone extensions](https://man7.org/linux/man-pages/man2/clone.2.html).

## Deferred userspace threading-library work

The kernel already provides clone, per-thread TLS/state, thread-only exit,
clear-child-TID notification, and futex WAIT/WAKE. The following library work
remains deferred while user VM, demand paging, TLB caching, entry hardening,
and PIE/dynamic loading are developed:

- Implement pthread create/self/equal/exit/join/detach, return values, attributes,
  guarded stack ownership, and safe joinable/detached thread reclamation.
- Add userspace-fast-path mutexes, condition variables, and once initialization;
  follow with semaphores and read/write locks. Specify timeout, signal,
  destruction, and lifetime semantics and test contention and lost-wakeup races.
- Integrate compiler-compatible ELF TLS with the thread runtime. PT_TLS and
  startup TLS layout are dependencies of the loader work; per-thread allocation,
  thread-specific keys/destructors, and future dynamic TLS need runtime support.
- Replace bucket-wide futex queue wakes with targeted waiter wakeups. Add
  hash-collision and many-contender tests; retain the atomic check/enqueue rule.
- Define shared-backing futex keys before supporting process-shared primitives.
  Robust-owner recovery, priority inheritance, requeue, cancellation, and full
  pthread/POSIX conformance remain separate extensions.
- Audit multithreaded fork/exec interactions with libc-owned locks and define
  atfork handling before presenting the library as generally fork-safe.

This is a TODO list, not a declaration of implemented pthread support.

## Accepted VM, isolation, and loader roadmap

These policies describe upcoming work, not enabled protections or loader support:

- SMEP and SMAP are mandatory CPU admission features on BSP and APs. Their CR4
  enablement and AC/entry-path audit belong to the isolation milestone; there
  will be no unsupported-CPU fallback.
- KPTI will always be enabled. Establish paired roots and a minimal entry area
  with flushing CR3 transitions before adding PCID caching.
- PCID tagging and INVPCID are independently detected capabilities. Support CPUs
  with neither and CPUs with INVPCID but no PCID; flushing CR3 loads remain a
  correct fallback. Never infer either capability from a CPU generation name.
- The next VM steps are reader/writer topology synchronization, page-table lock
  domains, bounded pinned copies, then anonymous demand-zero and immutable
  file/shared backing. Futex predicates must remain nonfaulting/nonblocking.
- Add per-CPU cached root pairs, generations and safe PCID reuse only after the
  paired-root invalidation and reclamation protocol works without caching.
- Extend the loader through PIE and compiler-compatible PT_TLS, then a native
  userspace interpreter and bundled shared libraries using the existing VFS.
  Persistent filesystems remain out of scope.
- Initial ASLR may use a small fast non-cryptographic PRNG with explicit seed
  policy and deterministic test controls. Do not describe its entropy or layouts
  as cryptographically secure. A stronger generator and possible RDRAND seeding
  are future work; cryptographic randomness is not a prerequisite for this stage.

Host tests exercise the production region index against an independent interval
oracle, including adversarial insertion/deletion, overflow and augmented gap
search work. Boot failpoints cover metadata/split/fork rollback, coalescing and
sparse unmap across a 1-TiB hole. The userspace suite requires concurrent region
split/coalesce coverage. The opt-in benchmark reports fragmented-region search
TSC ticks and visited nodes separately from functional tests.

## Userspace driver IRQ API

```cpp
long handle = irq_bind(TU_DEVICE_PIT, 0);
tunix_irq_event event;
irq_wait(handle, &event);
// Drain device work and clear a level-triggered interrupt condition here.
irq_ack(handle, event.sequence);
irq_unbind(handle);
```

Init receives the bootstrap PIT capability; descendants inherit the grant.
Binding grants exclusive process ownership of its firmware-resolved IRQ0 source,
not an arbitrary IDT vector. Mediated device_write8/device_read8 allow only ports
0x40..0x43 and only to the current owner. This provides a concrete driver without
granting IOPL or privileged controller ports. General capability delegation,
MMIO device grants, PCI/MSI discovery, DMA/IOMMU and generic IPC are future work.

The hard IRQ masks the source before APIC EOI and publishes an allocation-free
sequence notification. A normal preemptible userspace thread services the device.
Events coalesce; the sequence identifies notifications, not individual device
requests. Repeated waits may observe the same outstanding sequence until ack.
The driver must drain work before ack, particularly for edge-triggered devices.
An acknowledgement must match the currently delivered sequence; stale handles
and acknowledgements are rejected. A binding uses stable kernel storage with a
generation and owner PID. Fork never copies active binding ownership.

Unbind/owner exit masks and drains the route before discarding callback ownership.
Route/vector reservations survive as safe late-delivery tombstones and can be
reused for the same source after retirement. The existing BSP-only routing control
plane is preserved by temporary thread affinity; IRQ delivery itself does not
allocate, block or perform synchronous RPCs.

## Validation

`make test-userspace` and its `test-user-irqs` alias build an isolated self-test
image and require the final userspace marker plus subsystem markers. They default
to direct-host KVM, host,migratable=off and four CPUs; explicit TCG models remain
available through USER_TEST_* overrides. Existing smoke stops at kernel bring-up;
it alone does not prove userspace execution.

The suite covers deterministic VM allocation-failure rollback and COW OOM,
fork isolation, protection faults, EFAULT without status loss, clone/TLS,
SSE/AVX2 and capability-gated AVX-512, futex joining, arbitrary negative GS,
signal masks/pending/suspend/restart/nesting, signal SIMD restoration, recoverable
faults and privilege sanitization, stop/continue/kill, exec arguments/environment
and CLOEXEC, multithreaded fork/group exit, competing execs, concurrent nested
fork/reap stress, and real PIT IRQ notification/ack/exit/rebinding.
