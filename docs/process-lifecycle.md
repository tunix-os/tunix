# Process creation, signals and observation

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
| `aio_read`, `aio_write`, `aio_fsync`, `aio_error`, `aio_return`, `aio_suspend`, `aio_cancel`, `lio_listio` | [Asynchronous regular-file I/O](userspace-io.md#posix-asynchronous-file-io) |
| `execve` | Prepare replacement before commit, retire siblings, reset caught handlers/FP state, close CLOEXEC descriptors |
| `getpgrp`, `getpgid`, `setpgid` | Session-scoped process-group membership and wait/kill selection |
| `setsid`, `getsid` | Session creation/query, leader restrictions and retained SID identity |
| `tcgetpgrp`, `tcsetpgrp`, `tcgetsid` | Controlling-terminal session queries and foreground handoff |
| `futex` | Targeted WAIT/WAKE, relative WAIT timeout or native absolute-monotonic WAIT, atomic check/enqueue handshake |
| `clock_gettime`, `clock_getres` | Monotonic, realtime, current process and current thread CPU clocks; clocksource granularity |
| `clock_getcpuclockid`, `pthread_getcpuclockid` | Process-bound weak references; fork inheritance, exec preservation, current permission checks and stale identity rejection |
| `getrusage`, `times`, `clock`, `sysconf(_SC_CLK_TCK)` | Self and collected-child user/system CPU time; 100 ticks/second for times, 1,000,000 units/second for clock; see [process accounting](process-observation.md) |
| `alarm`, `getitimer`, `setitimer` | Process-wide realtime interval timer and coalesced SIGALRM; [timer contract](process-limits.md#process-interval-timers) |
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

### Clone flags and TID publication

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
and mapped until zero is observed with acquire ordering. A joiner can run before
the reaper returns from the futex wake. [Context changes](mount-namespaces.md#authority-and-process-entry)
wait for that cleanup to finish before replacing the process view.

TID pointers must be
four-byte aligned. An invalid/unmapped completion word cannot provide notification.
Exec clears the old image's completion word separately during replacement; this
is not a joinable pthread exit and must not be interpreted as one.

Threads
are not individually waitpid children. Sessions and terminal job control use a
signed userspace line-processing service with [direct terminal transport](terminal-direct.md)
and mediated fallback; see [job control](job-control.md) for authority and qualification.

### Task retirement and process finalization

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

### Task identifiers and resource budgets

CPU-local state and native affinity bitmaps follow discovered CPUs. Kernel
thread and process objects are heap allocated. Automatic admission uses one
eighth of managed RAM for charged backing and derives the thread and process
counts from the per-thread cost, within the scheduler accounting envelope.

Build overrides can select smaller budgets for testing. Userspace leaves 32
thread slots, eight process slots and up to 4 MiB for kernel work. Retired
objects remain charged until reclaimed.

Public PID/TID slots are sparse and
generation-aware; parent/child and process-group membership use intrusive indexes.
A group ID stays reserved after its leader exits until the group becomes empty.
Index pages and sparse SEM_UNDO rows consume the metadata byte budget.

Per-CPU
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
and SA_NOCLDWAIT discard it.

Stop and continue events have separate wait reporting.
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
metadata budget and its process/UID limits.

Each task lazily retains one spare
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
checks are implemented.

The signed userspace discipline recognizes ISIG characters;
the kernel targets only the current foreground group. Stop notifications wait for
all live threads to reach the userspace-return gate. Direct shared terminal
transport follows the [service dispatch contracts](service-dispatch.md).

Design references: [POSIX fork](https://pubs.opengroup.org/onlinepubs/9799919799/functions/fork.html),
[termination](https://pubs.opengroup.org/onlinepubs/9799919799/functions/_exit.html),
[signal concepts](https://pubs.opengroup.org/onlinepubs/9799919799/functions/V2_chap02.html),
[sigaction](https://pubs.opengroup.org/onlinepubs/9799919799/functions/sigaction.html),
and [Linux clone extensions](https://man7.org/linux/man-pages/man2/clone.2.html).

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
