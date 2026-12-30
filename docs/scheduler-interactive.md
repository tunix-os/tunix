# Interactive scheduling

Physical consoles use notification-driven input and terminal owners. Ordinary
services, drivers and foreground applications share CPU-local EEVDF scheduling.
Request length controls how long runnable tasks can wait between competing
deadlines. Weight still determines fair service. Changing request length
preserves a task's existing remainder, virtual lag and deadline until renewal.
A task alone on a CPU can continue ticklessly.

## Fair scheduling controls

| Control | Scope | Effect |
| --- | --- | --- |
| `nice`, `renice`, `getpriority`, `setpriority` | Process, process group or real UID | All live threads of a selected process use the same nice value. The range is −20 through 19, using Linux's weights. Nice 0 has weight 1024 and nice 5 has weight 335. A group or UID query returns the lowest nice value. |
| `RLIMIT_NICE` | Process | An unprivileged caller can change a process whose real or effective UID matches the caller's effective UID. Increasing that process's priority requires a soft limit of at least `20 - requested_nice`. The default limit is zero. A machine administrator can set any nice value. |
| `tunix_sched_set_latency(hint, 0)` | Calling thread | Selects renewal policy independently of weight or real-time priority. Pass 1 instead to set the default for subsequently created threads. |
| `tunix_sched_get_latency(process_default)` | Calling thread or process default | Returns the active hint or −1 with errno set. The native ABI also supports generation-checked access to sibling threads. |

Live reweighting charges execution at the old weight and preserves service debt
and remaining request time. Each runnable fair thread contributes its weight
independently. Fork inherits the calling thread's hint and the
process controls. New threads use the process default. Exec retains both the
surviving thread's hint and the process controls. Group and user mutations work
one process at a time and can report an error after updating other members.
For `getpriority()`, clear errno before the call to distinguish nice −1 from
failure. Experimental FIFO and shared-domain builds report ordinary defaults
and reject mutations with `ENOTSUP`.

| Hint | Request renewal |
| --- | --- |
| `TU_LATENCY_AUTO` | Follows `kern.sched.short_bursts`, enabled by default with workload groups. |
| `TU_LATENCY_INTERACTIVE` | Enables short-burst renewal for the thread. |
| `TU_LATENCY_BATCH` | Always uses the normal configured request length. |

Single-waiter timeouts finish in the timer interrupt on the CPU that owns
the wait. This lets a woken FIFO thread retire its timer immediately.
General timer callbacks still run in CPU-local deferred workers. Timer
profiling therefore records deferred delivery only for those callbacks.

Short-burst renewal caps the next request at 1 ms. The preceding CPU burst must
be shorter than 1 ms and the task must actually sleep for at least as long as it
ran. The current burst must also be under 1 ms at renewal. CPU time accumulates
across yields, preemption and migration. An immediate retry or yield cannot
create a short request. Initial requests use the configured length.

`kern.sched.wake_defer_ns` optionally lets an ordinary remote fair wake use a
busy CPU's imminent scheduling deadline. The wake is published under that
CPU's queue lock before notification is considered. A finite deadline within
the configured window on a qualified common-TSC system can avoid a separate
IPI. The default window is zero. Idle targets, migration, real-time and scoped
wakes retain immediate notification, with duplicate remote IPIs coalesced
until the receiving CPU handles the first.
[Runtime tuning](runtime-tuning.md)
The wlroots desktop measurements compare these settings using GPU completion
tails and background CPU progress.
[W9 graphics measurements](graphics-render-plan.md#wayland-w9)

## IPC handoffs

CPU-local EEVDF can overlap a short request and reply when spare cores
are available. The kernel derives the destination from a live stream
binding. Programs cannot name a thread to boost. Priority, affinity,
workload accounting and eligibility stay unchanged.

| Condition | Policy |
| --- | --- |
| One parked peer | An off-stack, untimed fair waiter can move from a busy home CPU to an allowed idle core in the same LLC. A broadcast keeps ordinary placement. |
| Both ends repeatedly share a busy CPU | If there is no idle local core, topology-aware LLC assistance may check a rotating peer outside the LLC. The hint expires across idle intervals. |
| Repeated indefinite input or event-set waits | After two short gaps, monitor the progress word with MWAITX or WAITPKG for up to `kern.sched.handoff_ns`. Require a common TSC and no other local runnable work. Check for pending work between hardware attempts. |
| No progress | Use the normal arm, recheck and sleep path. Misses skip successively more probes. The waiting thread pays for the time it runs. |

For comparisons, set [`kern.sched.handoff_ns`](runtime-tuning.md#scheduler)
to zero. This disables the kernel monitor window and the associated remote
probe. Same-LLC placement and userspace wait policies remain independent.

## Physical input wakeups

Only the current signed input owner can nominate its calling thread through
`TU_INPUT_WAIT_LATENCY_SENSITIVE`. A committed physical HID or normalized PS/2
report snapshots the owner incarnation at publication. The wait queue can
prefer one enrolled waiter with that exact source and owner. Other waiters
receive ordinary wakes, as do device inventory, seat changes, LED completion
and timer expiry.

| Scope | Budget and retirement |
| --- | --- |
| Physical input source | One grant per 2 ms across all CPUs. An unclaimed grant expires after 1 ms. Owner retirement revokes queued grants and the interval survives restart. |
| CPU-local EEVDF | One pending preference. Another source cannot replace or extend it. A preferred dispatch spends the CPU's 1 ms cooldown and protects at most 50 µs of fair execution. |
| Sleeping thread | Enrollment ends on wake, timeout or interruption. A queued preference leaves with its ready entry when the task migrates or retires. |

Real-time queues retain precedence, and preferred dispatch still requires
EEVDF eligibility. All execution charges the ordinary ledger. An imminent
ordinary scheduling point can consume the preference without an earlier
switch. Enable the policy for experiments with `kern.sched.input_wakeup=1`.

The keyboard benchmark joins the first fair decision to the input worker's
wake and dispatch, then follows seat send, compositor receive and the
application callback.
[Keyboard delivery benchmark](graphics-render-plan.md#wayland-key-latency)

## Workload identity

Every userspace process carries one accounted workload. Threads share it.
Fork and process-creating clone inherit it, and exec retains it. Run
`workload show PID` to inspect a group or `workload run PROGRAM ARG ...`
to start an application in its own group.

| Boundary | Workload placement |
| --- | --- |
| Boot and ordinary unattended processes | The system group until a launch boundary assigns a group. |
| Authenticated login | A new group under the authenticated UID, including an admitted SSH session. Concurrent logins share the UID parent and have distinct login groups. Credential changes preserve the launch identity. |
| Signed service or driver launch | A fresh group for the exact launch, including a restart of the same role. Ordinary descendants inherit it. |
| POSIX job control | A new process group can carry a job workload under its launch group. Pipeline members join only from the same enclosing launch group. A POSIX group change across workload boundaries preserves the launch identity and its normal job-control semantics. |
| Explicit application launch | `workload run` places its own single-threaded launcher in a fresh application workload and execs the command in place. Application descendants inherit it. Launching another application under the same login creates a sibling application group. |

Usage tracks direct members and the time previously charged to the group.
See [application resource controls](workload-resources.md) for group shares,
quotas and memory pressure. The authenticated UID parent is independent of the creation UID
used by task admission. See the [observation API](process-observation.md#workload-observation).

## Reproducing measurements

Run `make -j32 benchmark-interactive IOMMU_TEST_VENDOR=amd USER_TEST_CPU_PM=1
SERVICE_BENCH_VCPU_CPUS=1,2 SERVICE_BENCH_HELPER_CPUS=0,8,16,24` on the 9950X.
Repeat with vCPUs 1,9 and a separate `INTERACTIVE_RESULTS` directory for split
LLC. Guest LLC and sibling masks must match physical placement. On the N100,
select the Intel IOMMU, vCPUs 1,2, helpers 0,3 and CPU PM 0. Keep unrelated
builds and performance VMs out of the measurement interval.

The test uses a disposable BusyBox root with ext4 by default. Pass
`ROOT_FS=ext2` for comparison. The report records the mounted filesystem
and whether a competitor writes data (`writer=1`) separately.
A producer sends numbered events
through a raw controlling PTY. An independent consumer acknowledges each
delivery through a pipe. Absolute 60/120 Hz releases avoid drift and charge
every missed period. Each case retains 120 observations under zero, two and six
migratable competitors, with aggregate iterations and least progress by any
compute process. The mixed case replaces one of six spinners with buffered 64 KiB
writes over a reusable 4 MiB file and counts completed writes. Separate
pipe-driven synthetic frames wake a consumer to
blend a moving 96×64 rectangle into a memory surface under load. QMP keyboard
injections exercise the PS/2, input service,
physical VT and echo path with six competitors. Host key-to-serial time includes
QMP, virtual hardware, serial and host observation. For input through a live Wayland client, compositor and VirGL output, use the
[graphical latency benchmark](graphics-render-plan.md#wayland-w9).
It also records the input worker's wake-to-dispatch overlap for the final
32 isolated keys.

The runner rotates 1/2/5 ms requests, adaptive requests and the untimed
same-LLC wake experiment. `INTERACTIVE_PLACEMENT=1` selects paired fixed-1-ms
control and placement measurements. Every run verifies vCPUs and helpers
and saves its phases, frame skips, background work and placement in
`scheduler.json`. Set `INTERACTIVE_RESULTS` to preserve independent runs. Run
`python3 tools/interactive_fixture.py PATH/TO/scheduler.json` for a workload summary.

To compare wake placement with SMT exposed on the 9950X, use
`INTERACTIVE_PLACEMENT=1 INTERACTIVE_CPUS=4 SERVICE_BENCH_VCPU_CPUS=1,17,2,18`
with the same helper mask. Supply two ordered pairs of real SMT siblings.
This run interleaves the control, logical-CPU idle wake, and whole-core
idle wake at the same 1 ms request length.

Set `INTERACTIVE_DOWNLOAD=1 INTERACTIVE_PROFILE=0` with a separate results
directory to compare fixed 5 ms and 1 ms requests during 64 MiB HTTP-to-disk
transfers. The guest runs two compute competitors and the 120 Hz raw PTY
probe alongside its native HTTP client. A child timestamps fetch launch and
completion. Each trial records the overlap between the client lifetime and
the PTY probe, including worker startup and collection. The fixture checks
the final saved payload offline after stopping the guest.
The host serves the file on loopback through QEMU NAT. These results include
virtual NIC, socket-service and filesystem work.

## Attribution

Profiling builds keep bounded per-CPU timer-expiry, deferred delivery and
wake-to-dispatch histograms in log2 ns buckets (the final bucket saturates).
Wake-placement counters separate timed and untimed, off-stack single-pin wakes,
busy home CPUs, and available same-LLC idle physical cores. These are
observations at notification. Another worker can occupy a candidate before
dispatch. Unknown cache or SMT topology supplies no candidate.

The profiling image allocates one row per discovered CPU before AP startup.
The QEMU fixture follows a directory of guest physical pages, so the rows can
span noncontiguous RAM. Per-CPU rows also report dispatches and remote reschedule IPIs.

The latest
256 input trace records per CPU retain an opaque report sequence,
timestamps and the current worker's last notification and dispatch. The input
owner stamps the sequence into its private terminal-ring record. For echoed
input the host joins report publication, input fetch, shared-ring publication,
terminal consumption and emitted output by sequence. Repeats lack an originating
report and a coalesced output can represent several inputs.

The fixture reads per-CPU trace cursors while the guest runs, injects 32
isolated keys, then stops the guest to collect all 32 complete chains.
Stopping the guest immediately before injection distorts the first keystrokes.
Use `INTERACTIVE_KEYS=1` for a separate key-only sweep. No key values enter the trace.

The
instrumented image adds clock reads and diagnostic calls. Normal builds omit
these probes. Set `INTERACTIVE_PROFILE=0` for the separate full-LTO performance
image. It runs the same workloads and skips all host trace snapshots.

The service dependency benchmark correlates a leaf request's admission-to-claim
interval with its worker's most recent notification-to-dispatch interval. Only
the intersection counts. It also records whether every worker was executing a
previous claim at admission. These observations distinguish some scheduling
delay from already-occupied workers. Neither classifies the entire remaining
interval. The dispatcher rotates among clients, and workers rotate across
connections and slots. An outstanding dependency occupies a bounded
continuation. It grants no scheduling authority to the requester.

## Input wake attribution

The key-latency profile joins the physical report, runnable publication,
first scheduling decision, dispatch, seat delivery and application callback.
It associates placement with the waiting thread's kernel identity. Queue
destination, actual dispatch CPU and CPU at report fetch are recorded
separately. A direct selection on the idle stack has its own reason. A
retained runner can be explained by dispatch protection, fair eligibility,
virtual-deadline ordering or real-time precedence.

An unsafe IRQ return records the first observed pending reschedule that
could not switch on that CPU before a dispatch. This is evidence of an
unsafe boundary. It does not account for every interrupt-disabled interval
or establish which wake caused the pending bit. The runner associates the
stamp only when it falls between publication and dispatch.

The compositor trace retains the last frame callback's elapsed time,
thread CPU time, and synchronous export and present intervals. Off-CPU
time in the callback can contain both blocked and preempted intervals.
The operation boundaries identify which synchronous dependency overlapped
a pending seat packet. The desktop game fixture supplies a controlled sleep
outside those dependency intervals.

Detailed events are available in the profiling image and optional desktop
trace. The key runner drains the existing per-CPU diagnostic ring in small
batches. These batches set the capture cadence.
[Benchmark commands and baselines](desktop-performance-plan.md)

## CPU-local workload fairness

CPU-local EEVDF uses hierarchical workload accounting by default.
Build with `SCHED_WORKLOAD_GROUPS=0` for the flat control. Each CPU
schedules the runnable branches at its root,
then applies EEVDF again within the selected workload until it reaches a
thread. A sibling workload has one scheduling entity at its parent
regardless of how many workers it starts. Default weights are equal.
A thread's nice value sets its weight among direct peers. Realtime policy
remains CPU-local. Optional [application controls](workload-resources.md)
change the fair share or cap aggregate CPU time across cores.

| Event | Accounting |
| --- | --- |
| Run and preemption | The selected thread and each ancestor charge the same elapsed CPU service. The earliest policy event on that path sets the next deadline. |
| Last runnable thread blocks | Remove that branch from selection. Retain delayed debt until it settles, and lend the CPU to other runnable work. |
| Ready thread changes group | Resolve the current membership before dispatch. A thread already executing completes its current dispatch in the old ledger. Under concurrent edits, dispatch repairs one membership and makes progress. |
| Migration | Carry the thread's existing lag. Source and destination workload ledgers are local. A new destination branch starts with its local admission lag, while an existing branch keeps its local history. Affinity determines which CPUs each branch can compete on. |
| Last attached thread leaves a local branch | Reclaim its ledger. Sleeping attached threads keep their local ownership until retirement or migration. |
| Scoped input wake | One preference budget per CPU. Selection can reorder eligible threads inside the chosen leaf and still owes the usual CPU service. |

Lane backing is charged at thread admission in proportion to the maximum
depth of the workload ABI. It is independent of machine CPU count and
the number of jobs or users. Queue transitions use those preallocated
records. Dispatch never acquires the pool lock; newly attached and
retiring lanes briefly exchange records with the pool.
