# Process limits, usage and timers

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

`RLIMIT_FSIZE` limits regular-file writes and growth in bytes.

| Operation | At the caller's limit |
| --- | --- |
| Regular, vectored or asynchronous write | Accept the prefix below the ceiling. A nonempty write starting at or above it gives `EFBIG` and raises `SIGXFSZ`. |
| Append | Evaluate the actual EOF under the filesystem's write reservation. |
| `ftruncate`, `posix_fallocate` | Reject growth beyond the ceiling before changing size or allocation. Shrinking remains possible above a lowered limit. Shared-memory `ftruncate` applies the same growth check. |

Synchronous calls signal the invoking thread. AIO snapshots the submitter's limit, delivers the result through its completion record and signals the submitting process. [Linux write behavior](https://raw.githubusercontent.com/torvalds/linux/master/fs/read_write.c)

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

## Process interval timers

`alarm()` and `getitimer`/`setitimer(ITIMER_REAL)` share one timer per process,
including all its threads.

| Event | Effect on the process timer or signal |
| --- | --- |
| Arm | Replace the remaining duration and period. |
| Disarm (zero initial value) | Preserve the supplied interval for queries. An already-pending SIGALRM stays pending. |
| Fork | The child starts disarmed. |
| Exec | Retain the timer. Reset caught dispositions as usual, so the next expiration can invoke the default SIGALRM action. |
| Expire | Ordinary SIGALRM signals coalesce. An ignored signal is discarded; a blocked signal stays pending until unmasked. |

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
one-shot fires.

Control uses a per-process mutex, briefly locks state, and uses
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

### POSIX clock timers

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
same clock share an ordered index and one projected deadline.

A deferred worker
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
