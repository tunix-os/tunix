# Userspace, processes, signals, and driver interrupts

Tunix boots static and dynamically linked ELF64 programs in ring 3. Init is userspace PID 1 and adopts
orphaned children. The kernel ownership process is ID 0; internal kernel-thread
and ownership-group IDs are separate from the public userspace PID/TID namespace.
Public IDs are positive signed 32-bit values and may be recycled after all process,
task and group claims disappear. Internal generation-aware identities and owning
references protect against numeric reuse; exhausted generations retire their slot.
The default CPU-local EEVDF scheduler serves both kernel and user threads.

## Build and boot

```sh
make userspace
make disk
make run
make test-userspace
make test-userspace USER_TEST_CPUS=16
```

`mk/userspace.mk` builds freestanding libc/startup, `/bin/init`, `/bin/child`,
`/bin/keytest`, `/bin/service-demo`, `/lib/ld-tunix.so`, and `/lib/libtest.so`. The default also builds
and embeds BusyBox with `/bin/sh` and the reviewed applet aliases; see
[the native command suite](busybox-port.md). `BASH=1` selects optional Bash.

Native C/C++, libc, services, drivers and port builds share `USER_ISA_FLAGS` in
`mk/userspace.mk`: `-march=x86-64-v3` plus `-maes -madx -mxsavec -mxsaves
-mclflushopt -mxsaveopt -mpclmul -msha -mclwb -mshstk`. BusyBox and Bash inherit
these through `tools/native-cc.py`; flag changes invalidate their build inputs.
These enable compiler/intrinsic options, not permission to execute privileged
instructions: XSAVES remains privileged, and explicit optional hardware paths
must still check their capabilities. Kernel compilation retains its separate
GPR-only policy. `-fcf-protection=return` and ELF SHSTK properties accompany the
existing kernel/loader shadow-stack enforcement; `-mshstk` also enables intrinsics.

Services link Tunix's own pthread, synchronization and wait implementation through
`USER_COMMON` (native ports use `libc.a`), without host pthread/CRT libraries.
Bounded waits use qualified MWAITX/WAITPKG helpers when available, then park as
needed; unavailable hardware retains the documented fallback. ISA flags neither
bypass common-TSC/CPL3 qualification nor force one wait backend on every CPU.
See [synchronization](synchronization.md) for runtime selection and validation.

The kernel embeds their ELF bytes in read-only storage. GRUB loads the kernel and embedded
payloads from the raw-sector BIOS image
or the UEFI image's FAT32 ESP. Image creation needs no mount or host disk
installation; normal boot still needs no disk filesystem. `execve` resolves embedded
or explicitly mounted ext2 executables through the kernel VFS, including
relative paths. [Owned disk image snapshots](disk-exec.md) preserve lazy VM, fork,
interpreter and native DSO lifetimes. Writable filesystems and privileged set-ID transitions are now implemented;
see [the current filesystem contract](writable-filesystems.md). See [the IPC contract](ipc.md) for credentials, confinement,
channels/pipes, pathname Unix sockets and socket pairs, scoped services, descriptor passing, shared
backing/seals, SPSC rings and the implemented POSIX/SysV compatibility subsets.

Init receives a kernel-authorized service role tied to its authenticated static
image and process incarnation. `<tunix/service.h>` exposes self-role lookup and
controlled start of compiled entries, including restricted EDU and 82574L NIC hardware grants
and private instance-bound endpoints in qualified VT-d fixtures. The
[NIC service](nic.md) transports raw Ethernet; the separate
[network service](network-internet.md) supplies IPv4 ARP/ICMP/UDP/TCP and
[IPv6](network-ipv6.md) ND/SLAAC/ICMPv6/UDP/TCP with DHCPv4/v6 clients.
Ordinary exec and fork never acquire a role. Active role holders
cannot use CLONE_VM/CLONE_FILES to share state with a separate process; pthreads
within the same process remain supported. Hardware roles cannot fork at all,
preventing provider endpoints and shared request buffers from escaping to an
unendorsed child. Successful exec/exit revokes the role,
with instance slots and resource charges retained through reclamation/quarantine. See
[service identity and controlled launch](service-identity.md) for fixed startup
context, accounting, tests and remaining physical-provider/global-namespace limits.
Controlled connection handles can be inherited by confined clients. Init can
explicitly replace a retired provider behind the same private directory; clients
query its new identity and reconnect without implicit replay. The userspace
`service::Supervisor` helper handles readiness, wait status, shutdown grace and
explicit restart. It does not introduce a global registry or crash-restart policy.

`SELF_TESTS=1` includes the userspace regression program. `SELF_TESTS=0` builds
a small init that prints on VGA/serial, launches `/bin/sh` (or optional Bash/keytest via BASH=1/BUSYBOX=0), and reaps adopted children. Init remains alive; its termination is a fatal system error.
Descriptors 0–2 open `/dev/console`; stdin now reads PS/2 terminal input.
[VFS and keyboard design](vfs.md) documents shared open-file descriptions,
devfs, pathname resolution, terminal controls, testing and remaining limits.

## Entry, memory, and ownership

Each address space owns paired roots sharing its lower-half tables. The full
root borrows permanent supervisor branches; the restricted root maps only the
entry trampoline, IDT, per-CPU entry metadata, GDT/TSS, entry stacks and IST stacks. Dynamic
kernel PML4 branches are allocated before private roots exist and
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

### Userspace stack policy

`getrlimit`/`setrlimit(RLIMIT_STACK)` expose a process-wide soft/hard byte limit.
The initial defaults are 8 MiB/unlimited. Limits are inherited by fork/clone and
retained by exec; raising the hard limit requires effective UID zero.
BusyBox ash exposes `ulimit -s` in KiB; use `ulimit -Ss 16384` to change only
the soft limit, and `ulimit -Hs` to inspect the hard limit. Lowering
a limit does not remove existing mappings or resident pages. Limits are not RAM
reservations, and allocation or address-space collisions can stop growth sooner.

The main stack starts with up to 64 KiB of zero-fill virtual mapping and grows
downward on data faults or kernel user-copy misses. Each growth checks the calling
process's current soft limit, prepares replacement zero-fill metadata, and moves
a reserved 1-MiB inaccessible gap below the new lower boundary. Growth is batched
up to 64 KiB where space and the limit permit. Only touched pages acquire physical
frames; existing resident/COW pages stay in place. Fork copies bounds and guard
metadata; shared-VM processes share the mapping but retain their own limits.
Growth admitted by one shared-VM process is subsequently mapped for its peers.

No growth crosses a neighboring mapping or makes the stack executable. Ordinary
mapping/protection operations cannot remove or make the reserved gap accessible.
Explicitly unmapping/replacing the bottom stack mapping disables automatic growth
there. Faults beyond the limit or into a blocked gap deliver SIGSEGV. Compiler
`-fstack-clash-protection` probes large native C/C++ frames so they cannot silently
jump over a guard into an unrelated mapping. Handwritten assembly and externally
built applications must obey equivalent probing rules.

Pthread stacks have explicit, fixed virtual extents, configurable with pthread
attributes, and demand-paged backing. Their startup defaults are described below;
they do not use the main stack's automatic VMA growth. Each thread's CET shadow stack has its own guarded reservation and backing budget.
Alternate signal stacks remain outside the implemented subset. The native exec
argument budget and initial-stack fit are described in [disk exec](disk-exec.md). `test-userspace` exercises stack growth,
overflow, signal delivery, default/explicit pthread sizes and fork/exec limits;
bootstrap VM tests check lazy residency, independent fork growth and collisions.

### Demand paging and concurrency

Anonymous mmap reserves zero-fill regions without allocating data pages. Immutable
ELF segments populate file bytes and zero-fill partial pages/BSS on demand.
Backing metadata is shared across fork/splits; resident frames belong to
reference-counted PTEs with stable owned-page identities and explicit aliases.
Fork shares resident pages COW; untouched pages remain absent. See
[owned pages and residency](vm-pages.md) for fault preparation, compressed paging
and wait pins. Automatic pressure compression covers ordinary private and POSIX/
SysV shared pages; service/driver transport and CET backing remain wired. Disk
swap is unimplemented. Regular ext2/FAT32 mappings
share canonical reclaimable file pages; MAP_PRIVATE writes use anonymous COW.
See [file mapping contracts](vm-cache.md). Anonymous allocation failure becomes
SIGKILL after bounded reclaim, with an OOM diagnostic; file EOF/I/O faults
deliver SIGBUS. Guard and permission faults retain SIGSEGV.

A writer-preferring sleeping topology lock protects region/ancestor lifetimes.
Uncontended readers use per-CPU counters; their lease tokens retain the original
counter across migration. Writers close admission before draining every counter.
Faults and checked copies hold shared leases, then one of 32 page-address-striped
sleeping mutexes. Independent page domains can populate, COW and copy concurrently;
same-page operations serialize through shootdown and alias access. Ancestor
publication uses compare/exchange; losers release their private prepared table.
Mapping edits, fork and permission changes require an exclusive topology lease.
Immutable-source misses now pin the backing, prepare bytes without VM locks,
and revalidate the address-space generation, backing identity and logical offset
before installing a PTE. Discarded preparations release frames and backing pins
outside topology locks. The CPL3 checked-copy helper uses this same source path.
Checked copies preflight source misses outside topology, then retain topology
through the actual complete copy so fork cannot write-protect its frame mid-copy.
No copy retains an alias after its page lock. Regular-file faults use this preparation path with filesystem ownership
exclusion; shared write faults additionally admit dirty state before publication.
A valid buffer can still receive a partial copy if later page population runs out
of memory. Futex admission populates before taking queue locks; wait predicates
remain IRQ-masked, nonfaulting reads. Empty ancestors persist until space exit.

Unmap/protect seek resident leaves, so a terabyte of untouched reservation costs
a bounded page-table walk. Metadata splits are prepared before mutation; partial
unmap can return ENOMEM without changing topology. Remaining scalability work
includes preparing topology mutations outside the exclusive lease, smaller copy
leases, empty-table reclamation and shared file-page caches.

SYSCALL uses RAX for the operation and RDI/RSI/RDX/R10/R8/R9 for arguments.
RCX/R11 are clobbered. Tunix defines its own ABI in `include/tunix/abi.h`; familiar
Linux numbers/registers do not imply Linux binary compatibility. Kernel errors
are negative errno; libc returns -1 and sets errno in the calling thread's TLS.
Bootstrap TLS contains a self pointer at offset 0 and errno at offset 8.

KPTI is always enabled. Entry saves state on a mapped per-CPU stack, loads the
full root, clears AC, and transfers ordinary user frames to the current thread
stack before C++. Return copies the frame back before loading the restricted
root. SMEP and SMAP are required and enabled on every CPU; kernel user copies use
supervisor direct aliases and require no STAC window. Interrupt entry establishes
CPU-local GS; paranoid IST entry uses the kernel-programmed RDTSCP CPU index and
compares the actual GS base with the expected CPU pointer. User GS may be any
canonical value, including a negative address. A software IST probe exercises
the kernel-CS/user-GS transition window. Real NMI/MCE and kernel faults remain
fatal; user exceptions on ordinary stacks become process signals.

Returns initially use IRETQ. Signal contexts cannot import privileged selectors,
IOPL, NT, or VM flags. User RIP must be executable; ordinary user pages obey W^X.
Anonymous and regular ext2/FAT32 `mmap`, `munmap`, and `mprotect`, including
PROT_NONE, are supported. File mappings also support `msync`; see
[permission and synchronization limits](vm-cache.md).
The loader checks ELF sizes, ranges, alignment, segment permissions, and entry.
ET_EXEC and ET_DYN/PIE are supported. The kernel handles static relative
relocations and PT_TLS, and maps PT_INTERP through the immutable VFS. Main images,
the interpreter, library mappings, stack and bootstrap TLS use layout randomization;
ET_EXEC text retains its specified address. Layout choices use Fortuna when initialized,
with a non-cryptographic mixed atomic sequence/TSC fallback for early boot fixtures.
See [secure randomness](random.md) for source trust and readiness limits.
Stacks supply argc, argv, envp, AT_PAGESZ, AT_ENTRY, AT_PHDR, AT_PHENT, AT_PHNUM
and AT_BASE. The native auxiliary vector also supplies the exec-time managed
page count for `sysconf(_SC_PHYS_PAGES)`, including in capability mode.
Static TLS uses x86 variant II before FS:0; the bootstrap TCB preserves
self/errno at offsets 0/8.

The native interpreter grows its startup records from the acyclic dependency
graph and loads dependencies from `/lib` and `/usr/lib`. It validates ELF64/SysV
symbol and RELA table extents,
resolves symbols eagerly, applies RELATIVE/64/GLOB_DAT/JUMP_SLOT and classic TLS
relocations and userspace IFUNC resolvers, installs TLS, enforces segment W^X and GNU_RELRO, and runs dependency
constructors/finalizers. Compiler global-dynamic TLS uses its __tls_get_addr;
local/initial-exec offsets use the same startup layout. It rejects text relocations,
REL/RELR, symbol versions and unsupported relocation types. GNU-hash-only
libraries, audit/interposition controls, preinit arrays,
cyclic dependency initialization and general ELF/Linux ABI compatibility remain
outside this contract. Executable segments and file-backed library pages use
the kernel's demand-backed image API.
Runtime `dlopen`/`dlsym`/`dlclose`, dynamic TLS and reclamation after application
quiescence are described in [runtime-loader.md](runtime-loader.md).
See [exec argument accounting](disk-exec.md#argument-and-interpreter-scripts)
for the stack-derived argument and environment allowance.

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
online CPUs. Without PCID, both entry/exit CR3 loads flush. With PCID, each CPU
recycles tag 0 for full roots and tag 1 for its current restricted root. Scheduler
admission invalidates tag 1 before reuse; entry/exit can then use no-flush loads.
Both tags are invalidated on shootdown. INVPCID is required and also serves
context-0 flushes when PCID is absent. Multiple cached process
pairs and generation-based retention across scheduling remain future optimization.
Past PCID/CET/boot qualification is recorded in
[historical notes](historical_notes.md#cpu-boot-and-pthread-bring-up).

Ordinary kernel and IRQ code stays GPR-only. Switches eagerly preserve full
enabled extended state and TLS, including AVX-512 when available. Exec restores
the initial FP environment. The FXSAVE diagnostic build also disables compiler
AVX in userspace and tests the available SSE state instead.

## POSIX asynchronous file I/O

For regular files, libc submits a snapshot of each request to kernel VFS workers.
The kernel pins the open description after checking its rights. Closing or
reusing the descriptor cannot redirect an accepted operation. Keep the control
block and buffer valid until completion. Collect each result once with
`aio_return`. Fork starts with an empty request index. Exec and final exit
cancel queued requests and drain executing transfers before releasing the image.

Positioned requests can run concurrently. Appends and sync requests form
ordered fences on the same open description, including aliases from dup or fork.
`aio_suspend` parks on the specified requests. List submission reserves all
result identities before publishing any member. Request and waiter storage
grow against the kernel metadata budget. Worker concurrency follows online CPU
count. Tunix accepts a request priority delta of zero.

## Process and thread interfaces

| Interface | Contract |
| --- | --- |
| `getpid`, `getppid`, `gettid` | Process identity, current parent, and unique thread identity |
| `pthread_getschedparam`, `pthread_setschedparam`, `pthread_setschedprio` | Read or change a same-process thread's base policy and priority |
| `sched_getscheduler`, `sched_setscheduler`, `sched_getparam`, `sched_setparam`, `sched_rr_get_interval` | Query or change scheduling by process ID. PID zero selects the calling thread |
| `fork` | Separate COW space; parent receives PID, child receives zero; only calling thread survives |
| `clone` | Supported resource-sharing subset; new stack and optional TLS/TID stores |
| `_exit`, `_Exit`, `exit` | Process-wide termination; `exit` invokes registered atexit callbacks first |
| Raw thread exit | Ends only the calling thread; final thread exit ends the process |
| `wait`, `waitpid` | Child/group selectors, WNOHANG, WUNTRACED, WCONTINUED, status decoding, one reaper |
| `waitid` | P_PID/P_PGID/P_ALL, selected event classes, SIGCHLD details and non-consuming WNOWAIT |
| `posix_fadvise` | Validated open-file hints, ext2 access patterns and best-effort prefetch |
| `posix_fallocate` | Reserve blocks on writable ext2 without changing data or the file offset. Extends EOF as needed and returns the error number directly. Other writable filesystems can report `ENOTSUP`. |
| `aio_read`, `aio_write`, `aio_fsync`, `aio_error`, `aio_return`, `aio_suspend`, `aio_cancel`, `lio_listio` | [Asynchronous regular-file I/O](#posix-asynchronous-file-io) |
| `execve` | Prepare replacement before commit, retire siblings, reset caught handlers/FP state, close CLOEXEC descriptors |
| `getpgrp`, `getpgid`, `setpgid` | Session-scoped process-group membership and wait/kill selection |
| `setsid`, `getsid` | Session creation/query, leader restrictions and retained SID identity |
| `tcgetpgrp`, `tcsetpgrp`, `tcgetsid` | Controlling-terminal session queries and foreground handoff |
| `futex` | Targeted WAIT/WAKE, relative WAIT timeout or native absolute-monotonic WAIT, atomic check/enqueue handshake |
| `clock_gettime`, `clock_getres` | Monotonic, realtime, current process and current thread CPU clocks; clocksource granularity |
| `clock_getcpuclockid`, `pthread_getcpuclockid` | Process-bound weak references; fork inheritance, exec preservation, current permission checks and stale identity rejection |
| `getrusage`, `times`, `clock`, `sysconf(_SC_CLK_TCK)` | Self and collected-child user/system CPU time; 100 ticks/second for times, 1,000,000 units/second for clock; see [process accounting](process-observation.md) |
| `alarm`, `getitimer`, `setitimer` | Process-wide realtime interval timer and coalesced SIGALRM; [timer contract](#process-interval-timers) |
| `nanosleep`, `sched_yield` | Interruptible sleep with remaining time; explicit scheduling yield |
| `read`, `write`, `close`, `dup`, `dup2`, `fcntl` | Bootstrap console descriptors; F_GETFD/F_SETFD/CLOEXEC |

The CPU-local scheduler implements `SCHED_OTHER` at priority zero and
`SCHED_FIFO`/`SCHED_RR` at priorities 1 through 99. Explicit realtime grants
require machine-administration authority, including explicit pthread creation
and spawn attributes. Fork and default pthread creation inherit the caller's
base scheduling parameters. Explicit pthread parameters apply before the child
runs, and successful exec retains the calling thread's parameters. The libc
reaper starts with ordinary scheduling. See [scheduler policy](scheduler-plan.md)
for bandwidth and migration behavior.

A positive PID identifies the process leader. Cross-process queries require
matching credentials or machine-administration authority, and cross-process
changes require machine-administration authority. Capability mode limits
process queries to the caller's own process. Quantum queries report the RR
interval, the ordinary base request, or zero for FIFO. Use
`sysconf(_SC_PRIORITY_SCHEDULING)` and `sysconf(_SC_THREAD_PRIORITY_SCHEDULING)`
to discover fixed-priority scheduling on the running profile.

On the CPU-local scheduler, `PTHREAD_PRIO_PROTECT` implements priority ceilings
for private and shared mutexes, including recursive and robust mutexes. Making
a new ceiling grant requires machine-administration authority. The caller's
base priority must fit the ceiling. The ceiling setter takes a maintenance lock,
which permits updating a ceiling below the caller's base priority. Acquisition
and release use a checked state transition and a task-owned kernel record.
The final unlock withdraws the temporary priority contribution. Owner exit or
exec also withdraws it and marks robust mutexes recoverable. Each held record
charges metadata and backing residency against the task-resource budget.

`PTHREAD_PRIO_INHERIT` uses the same checked ownership records for private
and shared mutexes. A blocked waiter donates its effective priority through
the owner and any further priority-inherit waits. Live reprioritization
updates the chain, and admission rejects cycles with `EDEADLK`. Handoff
selects the highest-priority waiter, with FIFO ordering for ties. Locking an
inheritance mutex is available to ordinary callers. Donated priority comes
from the waiting thread's scheduler state, and robust owner exit uses the
same recovery contract as priority protection.

Clone accepts CLONE_VM, CLONE_FILES, CLONE_SIGHAND, CLONE_THREAD, CLONE_SETTLS,
PARENT_SETTID, CHILD_SETTID, and CHILD_CLEARTID. Thread creation requires VM and
SIGHAND sharing and exit signal 0. Separate-process clone requires SIGCHLD and
does not accept SIGHAND sharing. Other flags/combinations are rejected. Active
signal frames propagate through fork, but not onto a new shared-VM thread stack.
Native same-process clone also accepts `TU_CLONE_SCHED` with a
`tunix_sched_param` pointer in the sixth syscall argument.
On thread exit, clear-child-TID publishes zero with an aligned atomic release store only after
the task has retired, kernel thread storage is reaped, and its shadow mapping is
released; it then wakes futex joiners. The completion word must remain writable
and mapped until zero is observed with acquire ordering. TID pointers must be
four-byte aligned. An invalid/unmapped completion word cannot provide notification.
Exec clears the old image's completion word separately during replacement; this
is not a joinable pthread exit and must not be interpreted as one. Threads
are not individually waitpid children. Sessions and terminal job control use a
signed userspace line-processing service with [direct terminal transport](terminal-direct.md)
and mediated fallback; see [job control](job-control.md) for authority and qualification.

User task creator references transfer to retirement shards only after execution
leaves the active stack and root. The exit CPU selects a shard; its ordinary
worker can migrate, drains bounded batches and parks without a polling timer. Indexed
TID lookup pins delay reclamation until their last release requeues the task.
No registry-wide scan is needed to discover exit work.

The last reclaimed task owns process finalization. VM, file and semaphore-undo
cleanup runs on that worker. A queued controller phase uses scoped BSP execution
to retire IRQ ownership, then returns to the originating shard for exit-status
publication. Queue identity remains stable even when its consumer migrates. Status publication rechecks the
parent's auto-reap disposition to close concurrent SIGCHLD updates. Reparenting
also checks already-zombie children. Waiters claim status before copyout; EFAULT
releases the claim without consuming it. Process pins and creation incarnations
preserve relationships across numeric PID reuse.

Fork/clone/exec serialize image preparation. A sibling waiting for that mutex
checks termination, allowing competing execs and process-wide exit to retire it.
Exec unshares CLONE_FILES before CLOEXEC processing and a nonleader becomes the
public group leader. Spinlocks cover only metadata; allocation, blocking copies,
root retirement and RPCs occur outside them.

CPU-local state and native affinity bitmaps follow discovered CPUs. Kernel
thread and process objects are heap allocated. Automatic admission uses one
eighth of managed RAM for charged backing and derives the thread and process
counts from the per-thread cost, within the scheduler accounting envelope.
Build overrides can select smaller budgets for testing. Userspace leaves 32
thread slots, eight process slots and up to 4 MiB for kernel work. Retired
objects remain charged until reclaimed. Public PID/TID slots are sparse and
generation-aware; parent/child and process-group membership use intrusive indexes.
A group ID stays reserved after its leader exits until the group becomes empty.
Index pages and sparse SEM_UNDO rows consume the metadata byte budget. Per-CPU
timers use intrusive deadline trees without a fixed population cap. See
[the scalability plan](task-scalability-plan.md) for remaining scheduler, runtime
and VM limits; dynamic objects do not establish unlimited capacity. Fork/clone report EAGAIN for
admission/identity exhaustion and ENOMEM
for backing allocation failure.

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
A stop is reportable only after every live task reaches the userspace return gate.
That gate rechecks process stop/exit under the task lock before clearing a task's
interrupt request, so a concurrent group transition cannot lose the wake needed
to leave an interruptible syscall. The multi-owner network fixture repeatedly
stops/resumes the complete provider before testing unknown direct-I/O outcomes.

Libc supplies sigaction, sigprocmask, pthread_sigmask, sigpending, sigsuspend,
pause, signal, raise, kill, tgkill, sigqueue and signal-set helpers. SA_SIGINFO, SA_RESTART,
SA_NODEFER, SA_RESETHAND, SA_NOCLDSTOP and SA_NOCLDWAIT are supported. Restart
currently covers waitpid, futex, irq_wait and terminal read; nanosleep returns EINTR/remainder.
Sigsuspend restores the original mask after its handler. Signal entry preserves
the SysV red zone and uses a validated restorer trampoline.

`sigwait`, `sigwaitinfo` and `sigtimedwait` consume blocked signals. Ordinary
signals coalesce, keeping the first instance's information. Realtime signals
32 through 64 are selected by lowest signal number, then FIFO within the
process- or thread-directed queue. `RLIMIT_SIGPENDING` controls the receiver's
real-UID credits, and queued storage also consumes the system's metadata budget.
The kernel claims an instance under the process task lock. A thread-directed
instance takes precedence over a process-directed instance of the same number.
The waiter parks on a
private queue and timed waits use a relative monotonic timeout. A timeout
returns EAGAIN. A failed optional siginfo copyout returns EFAULT after consuming
the selected signal. `sigwait` reports errors directly and preserves errno.
Native libc requests the extended signal record for sender UID and event
payloads. Existing raw signal-wait and signal-action layouts remain supported.

Signal handlers may modify the exposed GPR context. Interrupted SIMD state is
saved in a protected kernel image and restored on sigreturn, avoiding untrusted
XRSTOR encodings. Protected frames grow on demand and count against the task
metadata budget and its process/UID limits. Each task lazily retains one spare
for ordinary repeated delivery. Nested handlers use the available stack space,
CET shadow stack and accounted metadata. Fork copies live frames and exec
releases them. Resource exhaustion during delivery terminates with SIGSEGV.
Use `sigaltstack` and `SA_ONSTACK` to put ordinary handler frames on a separate
userspace stack. CET continues to use the task's shadow stack. Private fork
inherits the alternate stack, while new threads and exec start with it disabled.
Editable SIMD ucontext and core files remain deferred.
Session membership also permits SIGCONT across differing UIDs within the same
session; ordinary signal credential and capability-mode checks remain enforced.
Controlling-terminal ownership and foreground control are implemented; see
[job control](job-control.md) for their acquisition, SIGTTOU and lifecycle rules.
Automatic orphaned-group HUP/CONT transitions and background read/write/control
checks are implemented. The signed userspace discipline recognizes ISIG characters;
the kernel targets only the current foreground group. Stop notifications wait for
all live threads to reach the userspace-return gate. Direct shared terminal
transport follows the [service dispatch contracts](service-dispatch.md).

Design references: [POSIX fork](https://pubs.opengroup.org/onlinepubs/9799919799/functions/fork.html),
[termination](https://pubs.opengroup.org/onlinepubs/9799919799/functions/_exit.html),
[signal concepts](https://pubs.opengroup.org/onlinepubs/9799919799/functions/V2_chap02.html),
[sigaction](https://pubs.opengroup.org/onlinepubs/9799919799/functions/sigaction.html),
and [Linux clone extensions](https://man7.org/linux/man-pages/man2/clone.2.html).

## Thread runtime

`<pthread.h>` implements create/self/equal/exit/join/detach, stack/guard/detach
attributes, thread-specific keys and pthread_sigmask. Supported operations follow
POSIX semantics; errors are returned directly without changing errno. The opaque
layouts are native tunix ABI version 1, not Linux/glibc binary layouts. Public
synchronization and ordered atfork handlers are implemented.
See [synchronization contracts and benchmarks](synchronization.md).

Static executables, static PIE and the startup dynamic graph share a versioned
TLS descriptor through native auxv tag `0x54550001`. The interpreter emits a
sized descriptor for larger module sets. Each record carries checked initialized
and zero-fill sizes, power-of-two alignment, its module ID and a variant-II
negative thread-pointer offset. Initializer bytes are
copied into immutable template storage, after static/dynamic relocations and before
constructors. Every pthread receives fresh templates and zeroed .tbss. ld.so's
`__tls_get_addr` uses that same immutable layout. Runtime-loaded modules use
separate per-thread dynamic TLS blocks without changing startup offsets; see
[runtime-loader.md](runtime-loader.md). Dynamic constructors run after libc registers the initial
thread, so they can use pthread APIs. The initial bootstrap TLS mapping and the
interpreter's superseded bootstrap descriptor are released during startup.

Managed threads expose the exec-time stack guard at FS:0x28 for x86-64 SDK
binaries and in `__stack_chk_guard` for native GCC. Fork inherits the guard
so protected frames can return in the child.
The FS:0 self / FS:8 errno prefix remains valid for raw clone. The reserved prefix
word is a registry-slot hint; libc validates the slot against FS:0 before reading
any full TCB fields. pthread_self and get/setspecific require no registry lock or
syscall. A raw-clone prefix is not automatically enrolled in the pthread runtime:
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
generations retire their slot rather than wrapping. Libc samples the finite
`RLIMIT_STACK` soft limit at program startup for default pthread stack size
(normally 8 MiB); an unlimited startup limit selects 2 MiB. The minimum is
16 KiB. Later limit changes do not resize existing pthreads or change that
startup default; `pthread_attr_setstacksize` selects an explicit extent.
These fixed virtual extents are demand-paged, with a 4-KiB low guard by default. Guards are rounded up to pages and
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
wrapper are not async-signal-safe. See [process and thread interfaces](#process-and-thread-interfaces)
for scheduling attributes and the mutex priority protocols.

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
gates and [historical notes](historical_notes.md) for platform-specific evidence.

`make test-pthreads` and `make test-sync` alias the complete userspace suite and require
the pthread and static-PIE markers before the keyboard prompt. Tests include
aligned initialized/zero TLS, errno, full-width
results, creator isolation, bounded destructors, stale keys/identities, guarded
and caller-owned stacks, create failure injection, join/detach competition,
autonomous detached reclamation, capacity exhaustion/recovery, initial-thread
join/exit/atexit, fork and exec. Dynamic constructors create and join threads;
the dynamic executable and DSO use separate aligned modules, and keytest checks
static PIE thread TLS (including relocated pointers) before its ready prompt in
self-test builds.
Test-only accounting checks that runtime mapping bytes return to baseline; it
is not a hardware performance benchmark or a general allocator telemetry API.

## Deferred userspace threading-library work

Current wait policy and validation are in [synchronization](synchronization.md);
selected bring-up evidence is in [historical notes](historical_notes.md#cpu-boot-and-pthread-bring-up).

Futex requeue remains future work. New libc state with locks must participate
in the fork transaction and child repair.

## VM and loader follow-up work

VM and loader foundations are implemented with explicit limits. Next
extensions include shared file-page caching/reclaim, shorter topology leases,
multiple retained PCID pairs per CPU, and a stronger ASLR generator/seed source.
The current PCID pair is safely reused at each scheduling admission; it does not
retain translations for inactive processes. The N100 now provides active-PCID
execution coverage; retaining multiple pairs remains a separate optimization.

Host ASan/UBSan tests now also exercise the production interpreter's malformed
metadata, relocation bounds, unsupported formats, weak symbols and TLS offsets.
Boot checks cover sparse demand reservations, restricted-root exclusions,
SMEP/SMAP and ELF rejection. Userspace races first-touch/COW faults and repeatedly
executes a dynamic PIE with shared-library TLS and constructors/finalizers.
Keytest independently exercises static PIE and compiler TLS.

Host tests exercise the production region index against an independent interval
oracle, including adversarial insertion/deletion, overflow and augmented gap
search work. Boot failpoints cover metadata/split/fork rollback, coalescing and
sparse unmap across a 1-TiB hole. The userspace suite requires concurrent region
split/coalesce coverage. The opt-in benchmark reports fragmented-region search
TSC ticks and visited nodes separately from functional tests. It also reports
concurrent 256-byte copyout/copyin costs for one shared space, with one worker
per CPU. These samples measure the current implementation; they do not establish
a speedup over the old lock or hardware performance from TCG.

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
granting IOPL or privileged controller ports. General hardware delegation remains gated.
Firmware-driven PCI discovery and
the separate opt-in VT-d/EDU grant runtime are described in
[device protection](device-protection.md); this PIT ABI does not confer their
authority. The delivered IPC subset is documented in [IPC](ipc.md).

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

## Shadow stacks and PKRU

Every native executable, interpreter and DSO must advertise the GNU SHSTK property.
The bundled toolchain uses `-fcf-protection=return` and marks the audited assembly
with the linker's `-z shstk` contract. Both loaders reject missing, malformed or
incompatible properties. IBT is not required and there is no CET-disable API.
`shadow_stack_status(uint64_t*)` reports `TU_SHSTK_ENABLED` through
`TU_ARCH_PRCTL/TU_ARCH_SHSTK_STATUS`; hardware CPUID exposes PKU availability.

Each user thread reserves 8 MiB for its shadow stack, with inaccessible pages at
both ends. The top 64 KiB is resident at admission. A hardware CALL or kernel
signal push at the resident frontier admits one more 4-KiB sealed page. Both
the process and the original real UID pay for growth under their task-byte
limits, and the global task-backing budget applies. Exceeding a limit faults
the thread. Fork copies the calling thread's resident chain and charges the
child for it. Threads absent from the child leave no shadow reservation there.
Clone with a new ordinary stack and exec start with fresh shadow chains. Kernel ownership
blocks ordinary mmap/protect/unmap/copyout from altering shadow regions. SSPs are preserved
explicitly on scheduling, independently of SIMD. CET policy
is immutable per CPU. Return validates the live task-owned reservation bounds
without a VM lock; only exec/retirement can replace/release that reservation.
Retirement releases mappings after the thread has left its stack and root.

Signals save SSP and extended state in kernel-owned nesting records. Delivery
pushes the handler restorer through a checked WRUSS helper, using a topology/page
lease and IRQ exclusion to pin the active root. A normal handler RET consumes that
entry; sigreturn verifies the expected SSP and restores the saved PKRU. Handlers
start with PKRU=0, as do exec and initial tasks. Fork/clone inherit current PKRU;
nested handlers restore their interrupted handler's rights. PKRU writes made by
the handler do not escape signal return. CET failures report SIGSEGV with
TU_SEGV_CPERR; protection-key faults report TU_SEGV_PKERR. Kernel CET faults are fatal.

All public mappings currently use key 0. Key allocation/assignment, public shadow
stack allocation for coroutines, language exception unwinding, and alternate
signal stacks remain unimplemented. Native setjmp/longjmp are described below.
Future APIs must coordinate
ordinary stack, SSP, PKRU and signal restoration. PKU is data-access control, not
instruction-fetch protection or an IPC authorization mechanism. Checked kernel
copies use supervisor aliases and currently bypass PKRU while enforcing VM
permissions; driver/service isolation continues to use process boundaries.

`make test-cet` runs userspace CET/PKRU tests and intentional kernel return,
shadow-store, direct-alias-store and shadow-guard violations. `test-xstate` checks
userspace PKRU preservation under all save backends. Success on a CPU without
PCID does not validate active PCID.

## Validation

`make test-userspace` and its `test-user-irqs` alias build an isolated self-test
image and require the final userspace marker plus subsystem markers. They default
to direct-host KVM, host,migratable=off and four CPUs. QEMU 11+ and KVM CET
virtualization are required; older TCG models cannot execute this baseline. Existing smoke stops
at kernel bring-up;
it alone does not prove userspace execution.

The suite covers deterministic VM allocation-failure rollback and COW OOM,
fork isolation, protection faults, EFAULT without status loss, clone/TLS,
SSE/AVX2 and capability-gated AVX-512, futex joining, arbitrary negative GS,
signal masks/pending/suspend/restart/nesting, signal SIMD restoration, recoverable
faults and privilege sanitization, stop/continue/kill, exec arguments/environment
and CLOEXEC, multithreaded fork/group exit, competing execs, concurrent nested
fork/reap stress, and real PIT IRQ notification/ack/exit/rebinding.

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
wait policy is immutable apart from explicit diagnostic overrides. Directory
streams have caller-owned buffers and no global libc registry; users serialize
access to a shared directory stream. Buffered stdio has a registry and per-stream
locks; fork quiesces streams before the allocator and resets inherited wait
state in the child. The TZif cache protects snapshot publication and conversion
with a short lock. Loading runs outside that lock. The general
allocator uses adapted musl mallocng with native mmap and a PAUSE/futex lock;
fork acquires that lock and resets its inherited wait state in the child before
application callbacks. Atomic free publication and allocation-slot initialization
follow the upstream allocator contract; in-flight sibling allocations can become
unreachable in the child, as with ordinary multithreaded fork.

This is an audit of the implemented libc, not arbitrary post-fork application
safety. Application mutexes/conditions/semaphores are not globally registered or
repaired. Quiesce them with atfork handlers or exec before reusing state owned by
vanished threads. Portable code still follows POSIX's post-multithreaded-fork
async-signal-safe restrictions. Tunix tests its stronger internal recovery with
child thread creation, key/atexit use and once recovery, without promising that
all application library calls are safe. Fork/pthread locking in a signal handler,
callback longjmp/unwinding/cancellation and dynamic unloading
of registered callbacks remain unsupported. New libc lock domains must join
the documented fork ordering and recovery audit.
CET, PKRU, signal-entry rights and the full enabled xstate mask are unchanged.


## Task resource limits and usage

`getrlimit`/`setrlimit` implement `RLIMIT_NPROC`, `RLIMIT_NOFILE`, `RLIMIT_FSIZE`,
`RLIMIT_SIGPENDING` and native
`RLIMIT_TUNIX_THREADS`, `RLIMIT_TUNIX_TASK_BYTES`, `RLIMIT_TUNIX_UID_TASK_BYTES`.
NPROC counts tasks charged to their **creation UID**, across processes, including
reservations and retirement; changing credentials affects future creations and
does not transfer existing charges. This is an explicit native policy, not Linux
credential-accounting compatibility. Root also obeys admission limits. Root may
raise hard limits; other callers may only lower them. Soft/hard limits inherit
through fork and survive exec. Lowering a task admission limit preserves existing tasks.
Threads includes internal pthread helpers; applications should leave headroom.

`RLIMIT_NOFILE` constrains newly allocated descriptor numbers and supplies
`sysconf(_SC_OPEN_MAX)`. Existing descriptors remain usable above a lowered
limit. Each process applies its own limit even when sharing the descriptor
table. The initial soft and hard limits are 1,024 and 4,096. A process can
raise its soft limit up to its inherited hard limit without privilege. The
sparse table grows on use under the configurable `fs.nr_open` ceiling.
[Linux initial descriptor limits](https://github.com/torvalds/linux/blob/v6.12/include/uapi/linux/fs.h#L33-L34).

`RLIMIT_FSIZE` sets a byte ceiling for regular-file writes and file growth.
Regular writes, vectored writes and AIO accept the prefix below the ceiling.
A nonempty write starting at or above the ceiling returns `EFBIG` and raises
`SIGXFSZ`. Append checks its actual EOF while holding the filesystem's existing
write reservation. `ftruncate` and `posix_fallocate` reject growth past the
ceiling before changing file size or allocation. Shrinking remains possible
above a lowered limit. `ftruncate` on a shared-memory descriptor applies the
same growth check. Synchronous calls signal the invoking thread. AIO snapshots
the submitter's limit, reports the result through its completion record and
signals the submitting process. [Linux write behavior](https://raw.githubusercontent.com/torvalds/linux/master/fs/read_write.c)

Task byte charges cover requested kernel Task/Thread objects, 96-KiB kernel
ordinary/shadow stacks, xstate pages, three managed-allocation metadata frames,
and resident user shadow backing. Global accounting additionally includes owner,
UID, identity-index and sparse undo metadata. User ordinary stack/TLS mappings,
heap rounding/slab caches, frame caches and page tables are excluded: these are
admission charges, not RSS. User-shadow backing is reported separately from
metadata. Reservations are acquired before allocation and retained until final
reclamation; clear-child-TID completion follows release of task charges.

`tunix_get_task_usage` returns a versioned native snapshot of global, process and
current-real-UID creation-account usage, peaks and denials; managed VA/backing and
extent metadata; cleanup backlog; and free/cached frames. Counters from distinct
locks are not one atomic snapshot. Queue/timer timing requires PERF_TESTS and
includes guest wall time, instrumentation and host descheduling. Shadow direct-map
split counts require SELF_TESTS or PERF_TESTS. No kernel addresses are exposed.
Detached pthread cleanup consumes an intrusive candidate queue, not full registry
scans. Fork repair still visits allocated registry pages to remove vanished siblings.


## General libc allocation (Bash foundation)

`malloc`, `calloc`, `realloc`, `reallocarray`, `free`, `aligned_alloc`,
`posix_memalign`, `strdup` and `strndup` use musl 1.2.6 mallocng with native
mapping and synchronization adapters. Allocations are at least 16-byte aligned;
zero-sized malloc may return an owned pointer. Tunix's `realloc(p, 0)` releases
`p` and returns null. Overflow fails with ENOMEM without releasing the original
allocation. `free` preserves errno; `posix_memalign` returns errors directly and
preserves errno and the output pointer on failure. `aligned_alloc` requires a
nonzero power-of-two alignment and a size that is its multiple.

Metadata has separate guarded mappings and upstream consistency checks. Its
cookie is seeded from mixed TSC/address/process values, **not cryptographic
randomness**. Secure startup entropy remains future work. Small-group reuse and
atomic free paths remain upstream; allocation uses a shared lock, so scalability
needs measurement before adding arenas/caches. Large realloc uses copy/free
because Tunix has no mremap. Whole freed groups unmap; optional interior-page
advice is omitted. Metadata reserves grow up to 8 MiB per region and remain for
process lifetime, with reusable metadata slots; this is not an RSS claim.

Guest tests cover sizes through 1 MiB, copy preservation, zeroing, overflow,
alignment, cross-thread free, concurrent churn and fork while siblings allocate.
The required marker is `userspace: libc allocation/fork passed`.


## Buffered stdio (Bash foundation)

The native opaque `FILE` layer provides fopen/fdopen/fclose, fread/fwrite,
character and line I/O, getline/getdelim, eight-byte LIFO ungetc pushback, EOF/error indicators,
setvbuf/setbuf, fflush, and 64-bit file positions/seeking. It also provides
freopen, recursive public stream ownership, unlocked byte I/O and opaque buffer
observations; see [portable libc interfaces](libc-portability.md) for contracts
and explicit-input prompt rules. Native stream ownership and I/O are separate
from the upstream formatting algorithms.

Each stream has its own PAUSE/futex lock and a default 4096-byte buffer;
stderr is unbuffered. Startup probes descriptors before application constructors;
stdout is line buffered on a terminal and fully buffered otherwise. Terminal
read APIs flush line-buffered output before acquiring the input stream lock.
Read/write calls serialize a whole operation on a shared stream. setvbuf is
supported before the first I/O operation; a caller-provided buffer remains
caller-owned until close. At least one pushed-back byte is supported.

fdopen takes descriptor ownership only on success. fopen uses real native open
flags; it cannot create or truncate immutable regular files. Buffered input
positions account for read-ahead and pushback. fflush on seekable input restores
the descriptor position; on nonseekable input with unread bytes it returns
ESPIPE and retains those bytes. Failed writes retain the unwritten buffered
suffix for clearerr/fflush retry. EOF and error state are independent.

The ordinary lock order is registry -> stream -> allocator. Individual I/O never takes
the registry while holding a stream lock. fclose marks its stream closed before
removing it from the registry. Fork acquires the registry and all stream locks,
then the allocator; this can wait for an outstanding blocking I/O operation.
Applications must arrange for such operations to complete before forking. This
is not cancellation-safe stdio or an async-signal-safe API. The child repairs
lock wait state before application atfork callbacks. Buffer contents survive
fork unchanged: callers should flush before fork when duplicate output is
unwanted. exit flushes streams after atexit callbacks; _exit and exec do not.

The guest marker `userspace: libc stdio/fork passed` covers embedded files,
line buffering, dynamic lines, offsets, EOF/pushback, nonblocking flush retry,
exit flushing, copied fork buffers and concurrent stream/fork recovery.


## Formatting and integer conversions (Bash foundation)

printf/fprintf/sprintf/snprintf and their va_list variants share musl 1.2.6's
formatting engine behind a native output callback. This includes integer length
modifiers, width/precision, positional arguments (up to NL_ARGMAX=9), %n, %m,
and double/long-double decimal and hexadecimal output. Native snprintf reports
the required size and terminates nonempty output buffers even when truncated;
capacities above INT_MAX fail with EOVERFLOW. sprintf remains caller-bounded.
perror and strerror provide static English C-locale diagnostics.

The initial formatting locale is C: the decimal separator is a period, and
wide-character output accepts ASCII, rejecting other values with EILSEQ.
This does not provide a general multibyte or wide-stream library. Private
frexpl/scalbn helpers retain musl's arithmetic using the native x87 long-double
layout. They run only in userspace and honor the existing SIMD/state build
policy, including forced FXSAVE. No host libm is linked into the guest.

vfprintf holds one stream lock for the complete call. A 256-byte stack buffer
coalesces fragments within an unbuffered operation; it flushes before returning.
This avoids per-fragment writes without changing buffering across calls. It is
an implementation choice, not yet a measured throughput claim. Existing stream
errors remain sticky, while a new call reports its own formatting/write result.
The errno value for %m is preserved across internal lock acquisition.

strtol/strtoul/strtoll/strtoull and strtoimax/strtoumax implement bases 2–36,
base-zero octal/hexadecimal detection, signs, end pointers and saturation with
ERANGE. Invalid bases fail with EINVAL; no-digit input returns zero and the
original pointer without changing errno. C23 binary prefixes are not supported.
atoi/atol/atoll and imaxdiv are also present. The ctype functions use the C locale
and support all unsigned-byte values plus EOF. Stream scanf and locale-specific
conversion variants remain pending.

`make test-libc-format` runs a native x86-64-v3 host differential harness against
the production formatter objects, covering 32,054 cases including random finite
floating-point values and four rounding modes. ASan/UBSan instrument the host
harness; the linked production formatter objects retain their production flags.
Guest tests require `userspace: libc formatting/conversions passed`, including
truncation, positional output, arithmetic limits, all-base round trips, concurrent
format/parse calls and stream errors.


## Floating conversion, environment and C locale

strtof/strtod/strtold and atof use the adapted musl floating scanner with a
string cursor, independent of native FILE storage. Decimal/hexadecimal input,
end pointers, infinities/NaNs, subnormals and directed rounding are supported.
The scanner preserves the input sign when cancellation under directed rounding
produces zero. `make test-libc-scan` compares production objects with host libc
across 32,340 cases; only the host harness is ASan/UBSan-instrumented. Guest tests
require `userspace: libc floating conversions passed` and exercise guard-page
boundaries, range errors, signed zero and decimal round trips. This does not
provide stream scanf or a complete public math library. Native sscanf/vsscanf
use the same scanner foundations; selected double-precision math is described
with the [Vim port](vim-port.md).

Startup publishes environ before constructors. getenv/setenv/unsetenv/putenv/
clearenv serialize libc access; setenv owns copies, while putenv retains the
caller buffer. Mutations prepare a replacement vector before publication and
reclaim only libc-owned strings no longer referenced by environ, including
interior-pointer references. Application-provided vectors are borrowed. Reclamation
currently scans owned strings against the environment; it is intended for small
shell environments, not a constant-time large environment index.

getenv returns a borrowed pointer whose lifetime must be synchronized with
mutations. Direct environ edits and caller-owned putenv buffers also require
application synchronization. The lock joins fork recovery before stdio and the
allocator; it is reset in the child. The original main envp remains a startup
snapshot; execve still receives an explicit environment vector.

setlocale supports C (including POSIX) and C.UTF-8 (including C.utf8). Empty-name
selection uses LC_ALL, category variables, and LANG in that order. Mixed LC_ALL
selections can be saved and restored. Localeconv uses C conventions and
strcoll/strxfrm use byte collation. C.UTF-8 changes the wide-character conversion,
classification and width rules described in [portable libc](libc-portability.md).
`newlocale` and `duplocale` return immutable category combinations. `uselocale`
selects one for the calling thread. Newly created threads start with the global
selection. The explicit-locale interfaces for character classification, case
conversion, collation, error strings, calendar formatting and locale queries
use the supplied locale without switching. Both installed locales share byte
collation, English messages and calendar names.

Wide stream I/O supports `fwide`, wide character and line reads/writes, and
`ungetwc`. The first byte or wide operation establishes orientation. The
stream captures its C or C.UTF-8 encoding when it becomes wide, and
`freopen` resets orientation. On a nonblocking stream, a partial UTF-8
character stays available for retry after an I/O error.

The `fwprintf`, `wprintf`, and `swprintf` families and their `va_list` variants
share the native numeric formatter and positional arguments. In wide formats,
width, precision for strings, return values and `%n` count wide characters.
`%s` decodes using the calling thread's LC_CTYPE. Output to a wide stream uses
the stream's frozen encoding. `swprintf` reserves room for a terminator and
returns a negative value if the result cannot fit.

`fwscanf`, `wscanf`, `swscanf` and their `va_list` variants share the native scanf
parser and numeric conversions. Field widths, Unicode scansets and `%n` operate
on wide input characters. Narrow destinations encode with the calling thread's
LC_CTYPE. The `m` modifier publishes the allocated destination after a match.
A wide input stream retains its own encoding and pushback preserves one complete
lookahead character.

`open_wmemstream` creates a write-only, seekable wide stream with no descriptor.
Writes store `wchar_t` elements directly and seek positions count those elements.
Seeking past the end defers allocation until the next nonempty write, which
zero-fills the gap. `fflush` and `fclose` publish the buffer and the smaller of
its length and the current position. The buffer has a trailing wide NUL at its
full length. `fclose` transfers ownership to the caller.

The byte-oriented printf family honors the calling thread's LC_CTYPE for
`%lc` and `%ls`. Width, precision and return counts use encoded bytes, and
precision stops before a partial UTF-8 character.
The guest marker `userspace: libc environment/locale/fork passed`
covers ownership, aliases, external vectors, locale precedence and mutation
concurrent with fork.


## CET-aware nonlocal jumps

setjmp/_setjmp save the x86-64 callee-saved registers, caller RSP/RIP and caller
SSP (RDSSPQ plus the returning frame), without a syscall or allocation.
sigsetjmp additionally queries the current signal mask when requested. The
native jmp_buf/sigjmp_buf layout is shared with the kernel in tunix/jump.h; it is
not glibc ABI-compatible. Headers declare returns_twice and noreturn appropriately.

longjmp/_longjmp/siglongjmp use TU_ARCH_JUMP under arch_prctl. The kernel copies
the complete buffer, validates flags/mask, an executable target RIP, ordinary
user RSP and upward-only stack movement, and an aligned SSP inside the current
task's shadow reservation. It then retires the suffix of active signal frames
crossed by the target SSP, optionally restores the saved mask, and installs the
registers/RSP/SSP as one return-to-user transition. Zero returns as one; other
int values are preserved. Rejected raw requests return EFAULT/EINVAL without
changing continuation state; the public noreturn wrapper traps on failure.

Jump buffers are mutable application storage, not authenticated continuation
capabilities. Bounds checks reject another thread's shadow reservation but do
not prove that a caller frame is still live. Jumping to an expired frame,
concurrently modifying a buffer, crossing C++ nontrivial destructors, or escaping
an interrupted unsafe libc operation remains invalid application behavior. Only
the current ordinary/shadow stack pair is supported: no alternate stacks,
coroutines, stack switching or new unwind-token mechanism is provided. A fork
child can use its inherited live continuation and copied shadow reservation.

The operation never imports user xstate images, writes shadow entries, enables
WRSS, or changes sigreturn validation. Floating-point state and PKRU retain their
values at longjmp invocation; unlike normal sigreturn, abandoned handler state
is not restored from the interrupted image. A handler begins with PKRU zero,
so a jump escaping that handler retains its current permissions. Applications
that later use protection keys must account for this explicitly. Mask-saving
siglongjmp restores the saved mask with SIGKILL/SIGSTOP excluded; a non-saving
jump retains the current mask, including handler-blocked signals. Pending signals
are processed against the installed destination and mask on kernel return.

The required marker `userspace: libc CET nonlocal jumps/signals passed` covers
300-level unwinds, reused buffers, return values, repeated signal escapes beyond
the signal-depth limit, inner-to-outer handler jumps followed by normal sigreturn,
FP-control preservation, cross-thread rejection, malformed raw requests,
concurrent threads and inherited fork continuations. Retain the existing CET
return/store/WRSS faults, forced-xstate, production boot and GPR checks when
changing these paths.

Reference contracts: [POSIX nonlocal jumps](https://pubs.opengroup.org/onlinepubs/9799919799/functions/longjmp.html)
and [Intel instruction reference (RDSSPQ)](https://cdrdv2-public.intel.com/671110/325383-sdm-vol-2abcd.pdf).


## Sorting and small POSIX helpers

qsort/qsort_r use adapted musl smoothsort, with bounded stack scratch and no heap
allocation; qsort_r uses the context-last calling convention. bsearch uses the
upstream binary search. Guest tests cover duplicate/random/reverse/sorted arrays,
concurrent callers, context forwarding, absent keys, odd record strides and
large records adjacent to guard pages. Preserve the marker
`userspace: libc sorting/search passed`.

Account lookup reads the caller's namespace-local `/etc/passwd` and `/etc/group`.
The immutable bootstrap image contains a locked root description (home `/`, shell
`/bin/sh`); writable roots may supply different records. Names never grant numeric
credentials. `getpw*`/`getgr*` use per-thread result buffers with pthread-key cleanup;
the `_r` interfaces use caller storage, preserve errno and publish a null result
for absent records. Short buffers return ERANGE without publishing a record.
Enumeration uses process-wide byte cursors and separate per-call streams, with no
account lock across I/O or fork. Restart enumeration after replacing a database.
Malformed records are skipped. Input lines and nonreentrant results grow as
needed. Reentrant lookups return ERANGE when the caller's output buffer is too
small. `getgrouplist`
deduplicates IDs and reports the required count. `initgroups` stages only the
memberships it finds and commits them through `setgroups`. The kernel supports
the Linux limit of 65,536 supplementary groups. Large sorted group lists share
immutable backing across forks and credential snapshots. Authentication and account
mutation use the separate [account service and console login](multi-user.md).

sleep/usleep use nanosleep and the existing monotonic kernel wait; interrupted
sleep rounds the remaining fraction upward. getpagesize reports the native
4096-byte page size. ttyname_r verifies the descriptor is a terminal and searches
the immutable /dev namespace by file identity; ttyname uses per-thread storage.
These calls neither create a controlling terminal nor add sessions/job control.
abort unblocks SIGABRT, invokes its disposition, and resets/re-raises if a handler
returns or ignores it. Guest tests check lookup ownership, short buffers, missing
accounts, terminal errors, interrupted sleep, and abort termination despite a
blocked, ignored or returning handler. The marker is
`userspace: libc account/sleep/terminal/abort passed`.

Public headers expose supported signal names as preprocessor constants, signed
64-bit time_t/clock_t, and single-byte C-locale MB_CUR_MAX/MB_LEN_MAX.
CLOCK_REALTIME and libc time use a validated boot RTC sample plus monotonic
elapsed time; this does not imply full POSIX time conformance. UTC calendar
conversion is described below.


access/faccessat now use native kernel path/permission checks; see docs/vfs.md
for real/effective IDs and capability confinement. sys/time.h owns timeval,
shared by sys/select.h so either include order is valid. Mode-test constants
describe node encodings without enabling their creation. bcopy uses overlap-safe movement and
bzero clears exactly the requested range. The expanded libc tests include these
helpers and path access.

### Calendar conversion subset

`<time.h>` now provides struct tm, gmtime/gmtime_r, localtime/localtime_r,
timegm/mktime, difftime, strftime and tzset. Gregorian conversion uses selected
musl 1.2.6 arithmetic with signed 64-bit seconds and overflow checking against
struct tm's signed-int year. timegm/mktime normalize out-of-range fields and
publish the normalized result only on success. A valid timestamp of -1 is not
an error; conversion overflow sets EOVERFLOW. Non-reentrant conversion functions
share one result per thread. difftime avoids signed subtraction overflow and
preserves small differences between large timestamps.

Local time supports UTC defaults, numeric offsets and recurring POSIX DST rules
in `TZ`. For example, `EST5EDT,M3.2.0,M11.1.0` selects the current US rule.
DST specifications with omitted dates use the same recurring rule. `mktime`
honors `tm_isdst` for repeated wall times and normalizes gaps forwards when
`tm_isdst` is negative. `tm_gmtoff` reports seconds east of UTC. The environment
snapshot uses the existing fork-safe lock. Converted rules and year transitions
are cached per thread. UTC conversion is independent of TZ.

Geographical names such as `America/New_York` use TZif files installed under
`/usr/share/zoneinfo`. Demo installs the `tzdata` package. Prefix a path with `:`
to request a file explicitly.
Privileged exec images restrict file selection to the system database. Libc
validates a private file snapshot, uses binary search for historic transitions
and interprets the recurring footer for future dates. Repeated lookups of the
cached file use userspace synchronization and require no filesystem access.
Copy `tm_zone` if retaining it across local conversions on the same thread.
Leap-corrected files return `ENOTSUP`. Recovery images use UTC by default.
`tzset`, `localtime`, `ctime` and `mktime` refresh `tzname`, `timezone` and
`daylight`. These globals describe recurring rules. Use `tm_gmtoff` and `tm_zone`
for a specific geographical timestamp.
[TZif format](https://www.rfc-editor.org/rfc/rfc9636.html)

strftime uses the C locale, including calendar names, composite formats, ISO
week numbers and numeric UTC offsets. It formats supplied timestamps and does
not read a clock. CLOCK_REALTIME and time are provided separately by the
RTC-backed clock path. Process interval timers use monotonic deadlines as described
below. CLOCK_MONOTONIC retains
its existing meaning.

`make test-libc-time` compares production calendar arithmetic and the formatting
algorithm with host libc over 30,031 cases, including negative and distant dates,
normalization, leap/century boundaries and output buffer limits. Native guest
coverage checks the wrappers, TLS isolation, error rollback and formatting.
The ext2 userspace test also checks TZif history, recurring post-2038 rules,
repeated and skipped wall times, malformed files and snapshot lifetime.


Native getcwd supports the allocating extension: a null buffer with nonzero size
allocates that capacity, and a null buffer with size zero grows storage on ERANGE.
The caller frees successful results. Failures free intermediate storage and retain
the kernel error; a nonnull buffer with size zero still fails EINVAL. Native Bash
uses this implementation rather than its directory-walking replacement.

## Persistent filesystem ABI

Writable ext2/FAT32 now use the common open/read/write/seek/stat/getdents path.
The libc subset adds creat, pread/pwrite, fsync/fdatasync, truncate/ftruncate,
mkdir/unlink/rmdir/rename/link/symlink/readlink and their implemented *at variants,
chmod/chown/fchmod/fchown and utimensat/futimens. FAT lacks persistent POSIX
metadata/links and returns ENOTSUP for unsupported operations.

Ext2 access/default ACLs, bounded POSIX.1e-style libc tools, nosuid/no_new_privs,
set-ID exec, auxv identity and secure_getenv are described in
[writable filesystems](writable-filesystems.md), including locking, dirty-media
refusal and limits. These APIs do not claim full POSIX or Linux compatibility.

## Checked copies for service interfaces

The private `tunix_copy_checked` primitive uses a kernel-supplied immutable RX
helper discovered through `TU_AT_CHECKED_COPY_V1`. It returns uncopied bytes,
preserves errno and may have written a destination prefix on failure. Ordinary
memcpy is unchanged. Demand/COW faults resolve normally; only audited data-copy
faults recover, without replacing application signal handlers or weakening PKU
or CET. See [checked-copy.md](checked-copy.md) for the ABI and tests. This does
not itself enable direct terminal transport or authenticate a shared request.

## Process observation

The production native process/system query APIs and precise statistics semantics
are described in [process observation](process-observation.md). They are separate
from task-admission budget usage. V2 adds user/kernel/IRQ CPU time and resident
RAM while preserving v1 scheduled-time and mapped-backing measurements. The
documented contracts cover POSIX accounting wrappers and the remaining clock-lookup/`ps` roadmap.

### Process listing compatibility

Native `tunix_process_query_v3` preserves the earlier observation layouts and adds
terminal device identity, bounded exec-time argv with credential-based disclosure,
creation UTC validity, neutral niceness and bounded runnable/sleeping evidence.
`ps` consumes v3 for effective-UID/terminal defaults, cumulative POSIX selectors,
full/long output and repeatable custom formats. `top` retains v2 interval sampling.
See [process observation](process-observation.md#v3-metadata-and-posix-style-ps)
for field units, error statuses, bounds, disclosure rules and compatibility limits.

## Native mount namespace descriptors

`<tunix/mount_namespace.h>` provides current-view handles, cloning, entry, query
and capability attenuation. `TU_NS_INSPECT`, `TU_NS_COPY` and `TU_NS_JOIN` are
independent rights; namespace IDs alone confer none. Handles are mandatory
CLOEXEC and transferable with SCM_RIGHTS. Derived handles preserve both native
rights and outer FD restrictions. No handle in this API grants mount-management
or storage authority. Confined processes cannot create/enter views.

Entry restores the handle's captured root/cwd attachment identities, preserving
the caller's umask and credentials. Detached/foreign captured attachments fail
with EXDEV. Previously opened directories stay usable in their original tree;
getcwd reports ENOENT when that location is outside the selected view. Absolute
paths use the selected root. Namespace membership survives fork and exec.

`unshare(CLONE_NEWNS)`, `setns(fd, 0/CLONE_NEWNS)` and process
`clone(CLONE_NEWNS)` form the supported Linux-style subset (not POSIX APIs).
Native threads share one process-wide view. Entry requires one actual kernel
task, including libc's hidden helper and retiring tasks. Libc quiesces its helper
before entry and recreates it lazily; application siblings cause EBUSY. Unsupported
CLONE_FS/per-thread combinations fail explicitly. Copy preserves shared/slave
relationships; `TU_NS_ISOLATE` requests a private cloned tree.

The additional native porting helpers and their limits are described in
[libc primitives and utilities](libc-primitives.md). They include long options,
pathname expansion, canonical paths, directory sorting and configuration queries.


## Process interval timers

`alarm()` and `getitimer`/`setitimer(ITIMER_REAL)` share one timer per process,
including all its threads. An arm replaces its remaining duration and period;
a zero initial value disarms it, preserving the supplied interval for queries.
Fork children start disarmed; exec retains the timer and resets caught signal
dispositions normally. Exec can therefore expose the default SIGALRM action.
Disarming does not withdraw an already-pending signal. Ordinary SIGALRM signals
coalesce; SIG_IGN discards them and a blocked alarm remains pending until unmasked.

Durations are relative nonnegative seconds/microseconds, with microseconds below
1,000,000. Invalid or unrepresentable deadlines fail with EINVAL. Observed time
rounds up to microseconds; alarm returns remaining seconds rounded up (saturating
at UINT_MAX when replacing a longer setitimer duration). A due queued expiration
remains observably armed until its callback commits. Periodic reload preserves
phase and skips missed periods rather than producing a catch-up burst. Signal
execution can be delayed by scheduling and masking; it is not a realtime promise.
The timer uses elapsed monotonic time and currently has no suspend/resume policy.

Old-value copyout precedes replacement; EFAULT leaves the old timer unchanged.
A NULL new-value pointer fails with EFAULT; it is not an alternate query or cancel
operation. ITIMER_VIRTUAL/ITIMER_PROF return ENOTSUP. `alarm` is POSIX; the interval-timer functions are the
BSD/Linux interface, removed from POSIX.1-2024.

The kernel embeds the timer in Process and uses the existing CPU-local deadline
tree and deferred consumer. No new worker, polling loop or per-timer allocation
is needed. A process pin outlives tree, queued and executing callback ownership;
it remains until cancellation/replacement or final-task retirement, even after a
one-shot fires. Control uses a per-process mutex, briefly locks state, and uses
owner-CPU RPC only to operate the CPU-local backend. No spinlock spans an RPC,
yield or user copy. Expiry never allocates or takes the sleepable action gate;
a brief disposition-publication lock serializes SIG_IGN/reset/exec transitions.
Targeted interruptible-wait registrations pin stack queue lifetimes under the
task lock; posting does not scan global futex/IRQ/terminal tables.

`alarm` replaces the timer in one pointer-free syscall; `getitimer` reads
kernel-authoritative state in one syscall without a remote RPC. Existing
[fast clocks](fast-clock.md) and [qualified wait helpers](synchronization.md)
remain the userspace path for cooperative short waits. Hardware waits do not
schedule signals while the calling process is descheduled and do not replace
asynchronous timer delivery.

`test-interval-timer` checks production arithmetic under ASan/UBSan.
`test-userspace` covers actual delivery, coalescing, ignored/default/reset actions,
failed copyout, registered sleep/pipe/poll/futex/terminal/IRQ interruption, thread sharing,
fork/exec semantics and cancellation/exit races. Timer changes also require the
normal service hardware/AUTO/masked, reference-clock, UEFI and LTO profiles.

POSIX timer objects support monotonic, realtime, process CPU and thread CPU
clocks, with one-shot and periodic deadlines and `SIGEV_SIGNAL`, `SIGEV_THREAD`
or `SIGEV_NONE`. Relative wall intervals and absolute monotonic deadlines use
the CPU-local timer queues. Absolute UTC
deadlines share an ordered wall-clock index with an event-woken worker. Clock
steps expire deadlines crossed by either anchor and preserve newly armed timers
that belong to the replacement anchor.

Each notifying timer reserves a notification record at creation. While it is
pending, further expirations update its overrun count. Delivery reports that
count in `si_overrun` and `timer_getoverrun` before recycling the record.
Timer IDs are process-local and survive only within the creating image.
Fork starts with an empty timer table, and committed exec and exit retire it.

CPU timers accept the two built-in CPU clocks and process-bound clock IDs for
the same process or a sibling thread. Foreign-process clocks return `ENOTSUP`.
They count user and kernel execution, excluding IRQ and sleeping time. The
first arm on a watched clock captures processor membership, and timers for the
same clock share an ordered index and one projected deadline. A deferred worker
confirms expiry against execution-accounting samples. It parks a sampled idle
clock and reuses the remaining CPU budget on resume. The scheduler uses a flag
check for an unwatched owner. Thread retirement freezes the final sample and
stops future accrual. Retained timer IDs report a disarmed timer and rearm
returns `ESRCH`.

### Process CPU limits

`getrlimit(RLIMIT_CPU)` and `setrlimit(RLIMIT_CPU)` report and set limits in
whole CPU seconds. Limits default to `RLIM_INFINITY`. The budget counts user
and kernel execution across the process's threads. Fork inherits the configured
limits with zero accrued CPU time. Exec preserves the limits and accrued time.
Raising the hard limit requires effective UID zero, as for the other limits.

At the soft limit Tunix sends process-directed `SIGXCPU` with `SI_KERNEL`.
The configured limit stays stable. Continued execution can generate one
more warning per additional CPU second, with coalescing for pending signals.
At the hard limit Tunix sends `SIGKILL`, including when the two limits coincide.
Zero is an immediate threshold. A limit already claimed by the timer worker
may be delivered during a concurrent replacement. Delivery latency depends on
accounting and scheduling. See the [Linux enforcement reference](https://raw.githubusercontent.com/torvalds/linux/master/kernel/time/posix-cpu-timers.c).

A finite limit shares the process CPU clock's existing worker and next-deadline
projection with POSIX timers. Unwatched processes retain the scheduler's
existing flag check. The first finite limit can allocate an accounted clock
watch and may return `ENOMEM`; a failed set leaves the previous limits in place.
`test-userspace` checks idle time, concurrent CPU consumption, fork/exec,
privilege changes, default and caught warnings, and process-wide hard-limit
termination.

## POSIX and System V IPC sizing

POSIX message queues accept a 255-byte name component after the leading slash.
The kernel allocates name entries and actual messages on demand. Messages of
the same priority retain FIFO order. Failed receive copyout leaves the message
available to a later caller.

New queues default to ten messages and 8 KiB per message. Set the defaults
through `fs.mqueue.msg_default` and `fs.mqueue.msgsize_default`. Ordinary
creation is bounded by `fs.mqueue.queues_max` (256), `fs.mqueue.msg_max` and
`fs.mqueue.msgsize_max`. Machine administrators can exceed ordinary ceilings
up to 65,536 messages per queue and 16 MiB per message. All creators remain
subject to `RLIMIT_MSGQUEUE`, which defaults to 819,200 bytes per real UID.
The reservation covers the configured payload capacity and one ordering record
per potential message. An unlinked queue retains this reservation until its
last descriptor or notification reference retires.

System V message queues use a demand-allocated ID and key registry and index
actual messages by type. Unqualified receives use arrival order. Qualified
receives preserve FIFO order within a type, including when selecting the lowest
type below a negative selector. Failed copyout leaves the message queued.

`kern.sysv.msgmni`, `kern.sysv.msgmax` and `kern.sysv.msgmnb` select the
live queue limit, maximum message size and initial per-queue byte limit.
Defaults are 32,000 queues, 8 KiB messages and 16 KiB per queue. As on Linux,
the queue byte limit also bounds its number of messages, including empty ones.
Queue owners can change `msg_qbytes` with `IPC_SET`; exceeding the current
system default requires machine-administrator authority. `IPC_RMID` withdraws
both registry keys and wakes waiters. Outstanding operations keep the old queue
alive until they release it.

System V semaphore registries and sets allocate on demand. Tunix uses Linux's
defaults of 32,000 sets, 32,000 members per set, 1,024,000,000 members in total,
and 500 operations per atomic batch. The corresponding tunables are
`kern.sysv.semmni`, `kern.sysv.semmsl`, `kern.sysv.semmns`, and
`kern.sysv.semopm`. Tunix bounds the set-size tuning range by the 16-bit
`sem_num` field, which can address up to 65,536 members.

Batches journal only their own operations and replay that journal in reverse
when a submission fails or must wait. The set lock covers tentative changes
and rollback. Scratch and newly needed undo records are prepared outside that
lock. `SEM_UNDO` tracks touched members in sparse per-process records.
Fork starts without undo records, exec retains them, and process exit visits
only its own records. Removal withdraws the ID and key, wakes waiters, and
detaches undo records without applying adjustments to the removed set.

Timers, message queues and asynchronous file I/O share a private
`SIGEV_THREAD` delivery queue. The
kernel enqueues an image-bound token using storage reserved at registration.
It wakes one libc receiver without using an application signal number or
allocating at expiry. Queue reads return tokens directly. Timer deletion and
queue withdrawal release libc registrations through the same queue.

Libc starts a receiver on demand and retires it when registrations empty. The
receiver does not extend process lifetime. Each notification runs in a detached
pthread with attributes and a signal mask copied at registration. Running
callbacks may finish after withdrawal or deletion. Applications own their
callback code, argument and any caller-supplied stack through completion.
Fork drops the inherited registry. Exec drops the old image's pending tokens.
Distinct `CLONE_VM` processes require separate libc runtimes for callbacks.

References: [alarm(2)](https://man7.org/linux/man-pages/man2/alarm.2.html) and
[setitimer(2)](https://man7.org/linux/man-pages/man2/setitimer.2.html).
