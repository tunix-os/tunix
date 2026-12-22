# Process observation and accounting

The versioned interface in `include/tunix/process_info.h` supplies observational
records for `ps` and `top`. It is available in production builds and does
not depend on SELF_TESTS, SCHED_DEBUG or PERF_TESTS. Native `ps`, batch `top`, and
interactive `top` consume these records; the screen
renderer lives in the userspace terminal service.

## Calls and continuation

`int tunix_process_query(struct tunix_process_query *)` wraps syscall 546.
Initialize `version=TU_PROCESS_INFO_VERSION`, `bytes=sizeof(query)`, and zero
all other fields. Optionally set `pid` to a positive PID. A successful call
returns zero and up to 16 records in `records`, with `count`, `after`, and `limit`
updated. Pass the returned query again to continue; `count=0` ends enumeration.
A PID-selected query returns at most one record. Reset both cursors to start a
new sample. A missing PID is an empty successful result.

The upper creation-incarnation watermark excludes later creations. Processes
that disappear before observation may be omitted. Each record owns a temporary
process pin; registry locks are held for at most eight examined entries at a
time. PID reuse does not reuse the monotonically increasing incarnation. These
IDs are observation keys, not authority handles for signaling or device access.
Individual fields are sampled under their owning locks; neither a record nor a
batch is a single atomic machine snapshot. Compare incarnation and image epoch
when associating samples across exit, PID reuse and exec.

Basic records are visible to ordinary unconfined applications, regardless of
UID. Capability-mode callers may select only their own PID. A
[confined process](confinement.md) also has self-only access unless it
belongs to a private worker domain and retains `TU_ALLOW_DOMAIN_INFO`.
In that case enumeration uses the domain's own process index. An outside
parent appears as PID 0. There is no command argument, environment, path-to-cwd, or kernel-pointer disclosure in this ABI.
Display names are bounded executable basenames, inherited on fork and replaced
only by successful exec. Controlled service launch uses its configured executable
name. Names are potentially untrusted text: consumers must escape control bytes.

The kernel validates version, exact v1 structure size, reserved fields, selector,
and syscall trailing arguments. Errors use normal libc errno translation;
invalid requests return EINVAL, forbidden queries EPERM, and inaccessible buffers
EFAULT. As with other copyout APIs, EFAULT may leave partial user-buffer writes;
save the original continuation before retrying. Kernel pins and locks are released
before copyout. The bounded kernel bounce buffer can fail with ENOMEM.

## Record semantics

- Identity: PID, PPID, process group, session, incarnation and exec image epoch.
- Credentials: real/effective UID and GID, not creation-resource-account ownership.
- Lifecycle: live, stopped, exiting or zombie; live thread count and a controlling
  terminal presence bit. `live` does not distinguish runnable from sleeping.
- Timestamps: creation and sample times in monotonic nanoseconds.
- `scheduled_ns`: accumulated scheduled execution across this process's threads,
  including completed threads. Fork starts a new account; exec retains the
  process's account. It excludes idle continuation time but includes interrupts
  and kernel work while scheduled, and VM host descheduling. It is **not** a
  POSIX user/system CPU-time split or hardware residency measurement.
- `virtual_bytes`: total registered user VA extents, including reservations,
  special mappings and guard extents. It is not private committed memory.
- `backing_bytes`: the VM's existing mapped-page accounting multiplied by page
  size, including shared/COW references, shadow backing and device mappings.
  It is **not RSS**, private physical RAM, or the resource-admission byte charge.
  Processes sharing a VM report that same space's values; summing them double
  counts shared mappings.

`valid` bits independently qualify time, memory and name/image fields. An exec
in progress may omit name/memory rather than make an observer wait for exec.
Once the image lock is acquired, a sleepable exclusive topology lease protects
VM counters; page tables are never scanned to produce a sample. A retired VM
has no memory-valid bit. A contended execution-account publication may omit the
time-valid bit. Values without validity must not be displayed as measured zero.

## System statistics

`int tunix_system_query(struct tunix_system_info *)` wraps syscall 547. Set
`version=1` and `bytes=sizeof(info)`. It reports monotonic sample time, online CPU
count, page size, physical allocator free pages and cached frame pages. Free and
cached pages are separate categories. It also reports scheduled execution time
and validity for each online CPU (up to 64), including kernel workers. Aggregate
CPU load can be derived from interval deltas; this is not user/system/IRQ/idle
attribution. This call rejects capability-mode callers.

`tunix_system_query_v3` extends the v2 CPU sample with managed pages,
physical file-cache backing and estimated available pages. Available pages
combine the free bitmap, allocator's per-CPU free reserve and file-cache
backing, clamped to managed RAM. Cache pages may need writeback or a pin to
retire before reclaim. The cache sample uses an existing O(1) physical-frame
counter, so aliases and file mappings do not multiply it. The older system
query layouts retain their original meanings. Versions 1–3 return EOVERFLOW
when their fixed arrays cannot represent every online CPU.

`tunix_system_query_v4` accepts a caller-sized CPU range. Initialize version
and bytes, leaving capacity zero to read memory totals and the online count.
For CPU samples, set rows to a writable array of `tunix_cpu_sample`, capacity
to its length and first_cpu to the starting index. The returned count is the
number written. The caller can request all CPUs at once or visit successive
ranges. htop keeps two CPU samples sized from this interface.

Scheduler accounting has one cache-line-aligned shard per CPU per kernel process
owner, plus CPU totals. Only the owning CPU writes its shard with interrupts
masked. There is no process-wide atomic increment shared by executing CPUs.
Atomic sequence publication bounds readers to eight attempts and does not expose
partially published totals. Live intervals contribute without a reschedule or an
IPI; completed intervals remain until final owner destruction. Account storage
is included in the normal owner object resource charge. No performance speedup
claim is made; this adds work to dispatch and return paths.

The region index maintains extent-byte totals on successful insertion/removal,
so memory queries do not traverse all mappings. Existing allocator/resource
statistics remain available through `tunix_get_task_usage`; their budget charges
are deliberately kept separate from these VM measurements.

## V2 CPU attribution and resident RAM

`tunix_process_query_v2()` and `tunix_system_query_v2()` use the same syscall
numbers with version 2 and the exact v2 structure size. V1 requests remain
supported with their original layout and semantics. The process record embeds
its original fields in `base`; the system structure embeds its original record
in `base` and adds a parallel CPU-times array. Initialize `base.version=2` and
`base.bytes=sizeof(the entire structure)` for a system request. Process query
headers remain at the top level. Continuation, visibility and error rules are
identical across versions.

Process v2 adds `user_ns`, `kernel_ns`, `irq_ns`, and `resident_bytes`.
`base.valid & TU_PROCESS_CPU_VALID` qualifies the three CPU counters together;
`TU_PROCESS_RSS_VALID` qualifies resident bytes. System v2 adds user, kernel,
IRQ and idle nanoseconds per online CPU; `base.cpus[i].valid` separately carries
`TU_CPU_SCHEDULED_VALID` and `TU_CPU_MODES_VALID`. All counters are cumulative;
utilities compute deltas between samples with the same incarnation. A process
can accumulate more than one second per wall second across concurrent threads.

The CPU modes follow actual scheduler and privilege transitions:

- Dispatch starts kernel time; syscall and recoverable user-fault entry change
  user to kernel time. The final return-to-user hook starts user time, including
  the short assembly return interval. Context-switch assembly belongs to kernel
  time. Signal delivery and fault resolution are kernel time, handlers user time.
- Maskable interrupt dispatch has its own bucket. Nested dispatch restores the
  previous category. Its entry/return assembly is charged to the adjacent mode.
  NMI, double-fault and machine-check handlers do not mutate these single-writer
  accounts; their time remains in the interrupted category. This avoids a nested
  writer corrupting an interrupted sequence publication.
- Descheduling freezes thread/process accounts. CPU time outside a scheduled
  thread is called idle here, including scheduler selection/retirement overhead;
  it is not a hardware C-state residency measurement. Each CPU's mode timeline
  starts at its local scheduler initialization, not at reset.
- Process totals include exited threads and survive exec and zombie retention.
  Fork receives a fresh owner/account. Per-thread timelines are retained through
  kernel thread retirement. Current-thread and referenced thread clocks expose
  those counters; public per-thread enumeration remains pending. IRQ time is observable but
  excluded from the user-plus-kernel CPU time intended for `ps` TIME.

Counters use Tunix's qualified common TSC or its normal reference-clock fallback.
They still include host descheduling while a guest interval is active; there is
no steal-time source. CPU/process/thread publications are independently sampled,
not one globally consistent transaction. Eight failed publication retries clear
validity rather than spin indefinitely. All shared fields are atomic; release/
acquire sequence publication uses CPU-local stores without locked increments on
x86. No lock, allocation, IPI or process-wide shared increment is added to the
mode transition. Clock fallback retains its existing synchronization needs.
This implementation has functional coverage, not an overhead benchmark.

Resident RAM is the existing resident leaf-reference count minus explicitly
classified MMIO leaves. This adds no extra shared increment to ordinary page
faults. Lazy reservations do not count until faulted; PROT_NONE backing does.
COW counts in each address space before and after copying. Each mapped shared
alias counts separately, so summed RSS is not unique physical memory.

User CET
shadow pages, helper pages, borrowed terminal rings and trusted device DMA RAM
count; page tables, kernel stacks, unmapped cache pages and device registers do
not. The device provider explicitly marks DMA RAM at reservation; cache type
alone is not evidence of RAM.

Activation/revocation maintains the MMIO subset
under exclusive VM topology ownership. A query takes that same topology lease
and performs constant-time reads; it never scans PTEs. Processes sharing one VM
report the same VM totals. Retired VMs have no RSS-valid bit; peak RSS and an
account retained across exec are not implemented.

## POSIX evolution and remaining statistics

Fixed-width IDs, byte units, monotonic nanoseconds, explicit validity and lifecycle
ownership support POSIX wrappers without adopting Linux `/proc` or BSD
`kinfo_proc` layouts. Version 1 requires its exact size; extending records requires
an explicit version negotiation/update while preserving v1 support.

Remaining extensions include peak resident usage, per-thread enumeration and
load averages. Self/collected-child usage, process/thread CPU clocks, bounded
runnable/sleeping state and terminal device identity are implemented below.
Unavailable measurements retain explicit validity rather than being synthesized
from a vaguely similar counter.

## Native usage and POSIX accounting

`tunix_usage_query()` (syscall 548, `include/tunix/usage.h`) is a separate native
v1 interface. Initialize `version=TU_USAGE_VERSION`, `bytes=sizeof(tunix_usage)`,
`kind=TU_USAGE_PROCESS` or `TU_USAGE_THREAD`, and `reserved=0`. It returns self
user/kernel nanoseconds, collected-child user/kernel nanoseconds (zero for THREAD),
a monotonic completion timestamp, and clocksource resolution. Requests are self
only and allowed in capability mode. The calling task pins its process/owner.
No allocation or global process enumeration is needed. Version, size, selector,
reserved and trailing arguments are checked; inaccessible buffers return EFAULT.
Copyout runs without account/registry locks and can partially modify the buffer
on EFAULT. The snapshot's independently sampled fields are not a simultaneous
machine-wide transaction.

Process sampling retains the bounded per-CPU publication fast path. If a shard
is contended, the existing synchronous RPC samples on its owning CPU with IF
clear. This guarantees a stable publication without an unbounded reader spin or
an unavailable/zero measurement. The caller holds no spinlock or preemption
exclusion; it retains its owner for the whole RPC. Current-thread reads briefly
mask interrupts to prevent migration or an accounting writer during the read.
Neither path changes the hot mode-transition protocol. The existing RPC has a
bounded fail-stop timeout for an unresponsive CPU. Invalid internal sampling
context returns EIO; ordinary publication contention does not become EAGAIN.

Final self usage is frozen after all user threads retire and before zombie
publication. A successful terminating wait transfers self and previously
collected descendant usage under the relationship lock, atomically with registry
removal. Failed status copyout, WNOHANG without a result, stop/continue reports,
and mere zombie observation transfer nothing. Competing collectors charge at
most once.

If automatic collection wins while a wait is copying status, that
wait returns ECHILD rather than falsely reporting a second successful reap.
Reparenting transfers collection authority, not accumulated child charges.
SIGCHLD ignore and SA_NOCLDWAIT discard uncollected usage. Fork starts fresh
self/child accounts; exec preserves them. Checked aggregation records
sticky overflow and reports EOVERFLOW instead of wrapped totals.

Libc provides:

| Interface | Contract |
| --- | --- |
| `getrusage(RUSAGE_SELF/RUSAGE_CHILDREN)` | Required `ru_utime`/`ru_stime`, normalized timeval values truncated to microseconds |
| `times()` | Self/collected-child `tms` counters; return value is elapsed ticks since boot |
| `sysconf(_SC_CLK_TCK)` | 100, independent of scheduling frequency; other selectors currently return EINVAL |
| `clock()` | Self user+kernel time since process creation; `CLOCKS_PER_SEC=1000000`; unavailable/unrepresentable values return -1 |
| `clock_gettime()` | Adds `CLOCK_PROCESS_CPUTIME_ID` and `CLOCK_THREAD_CPUTIME_ID` alongside existing realtime/monotonic clocks |
| `clock_getres()` | All four clocks; NULL output validates the ID without writing |

Time and clock types remain signed 64-bit. Native uint64 nanoseconds divided by
10^7 always fit `clock_t`; the `clock()` seconds/fraction conversion checks its
signed result. CPU clock summation and child/process aggregation check overflow.
`struct rusage` intentionally contains only POSIX's required time fields; BSD/Linux
RSS, fault and context-switch fields are not synthesized. No RUSAGE_THREAD or
wait4 extension is claimed. Standard output structures are libc-owned layouts,
not aliases of the native query. Callers must supply writable output objects.

Resolution is the selected clocksource period rounded up to an integer
nanosecond, not a read-overhead or accuracy guarantee. Kernel/IRQ attribution,
clocksource calibration, cross-CPU sampling and host descheduling retain the
limits described above. CPU clocks exclude IRQ time. Userspace-service execution
is charged to that service, not added to its clients. Process CPU limits and
CPU timers share this accounting. See [process CPU limits](process-limits.md#process-cpu-limits)
for enforcement and [fast clocks](fast-clock.md) for clock-setting support.

The v3 interface and POSIX-style `ps` metadata, selection and formatting are
described below. V1/v2 observation layouts remain supported. POSIX specifies
`ps` behavior, not Tunix's process-table transport or `top`.

Reference contracts: [POSIX getrusage](https://man7.org/linux/man-pages/man3/getrusage.3p.html),
[POSIX times](https://man7.org/linux/man-pages/man3/times.3p.html),
[POSIX clock](https://man7.org/linux/man-pages/man3/clock.3p.html), and
[POSIX clock_getres](https://man7.org/linux/man-pages/man3/clock_getres.3p.html).
These are the POSIX.1-2017 standard text reproductions, not Linux syscall contracts.

## Process-bound CPU clock references

`clock_getcpuclockid(pid, &clock)` and `pthread_getcpuclockid(thread, &clock)`
return zero or an error number directly; they do not set errno. The resulting
signed 32-bit clock IDs work with `clock_gettime` and `clock_getres`, whose normal
-1/errno convention is unchanged. PID zero selects the caller's process. Invalid
PIDs/thread lifetimes return ESRCH, forbidden targets EPERM, and null output
pointers EINVAL. The existing built-in self-clock constants need no table entry.

IDs are process-bound weak references. Entries allocate on demand in a
process-local index keyed by both token and target. Repeated lookup of the
same target returns the same ID. Published entries hold no task or process pin.
Fork copies the entries, token sequence and observation floors. Exec preserves
them.
Copying an integer to an unrelated process does not transfer its interpretation
or permissions. Same-process threads share the table; cross-process CLONE_VM
children receive an independent copy. Controlled service launches start empty.

A reference contains the PID plus process identity generation, and optionally a
TID plus the kernel thread's unique 64-bit incarnation. Slot generation alone is
insufficient: exec by a non-leader can reuse the leader's TID/identity reservation
for a different kernel thread. Libc captures the calling thread identity before
application code starts and refreshes it after fork; a pthread registry pin keeps
that capture alive through lookup but does not pretend to pin the kernel TID.
Task-index lookup tests visibility before accessing the kernel-thread pointer.

### Who may sample a CPU clock?

| Caller and target | Authority checked at lookup and again at read |
| --- | --- |
| Own process or thread | Allowed, including in capability mode. |
| Another process, unconfined effective root | Allowed. |
| Another process, other unconfined caller | The caller's effective UID must match **all three** of the target's real, effective and saved UIDs. |
| Foreign thread, or foreign process in capability mode | Denied, including when the caller inherited a reference. |

A clock reference identifies its target. It grants no lasting permission to inspect it.

Zombie processes and exiting/retired threads are expired targets. Stale/unknown
clock reads and resolution queries return EINVAL. Exec preserves references to
surviving identities, but references to terminated or rekeyed threads expire.
A read that proves a target expired releases its record. Admission sweeps
expired targets as the table grows and retries once under allocation pressure.

A live target keeps its token across permission changes. Tokens begin at 16,
increase monotonically and never reuse an old value. Exhausting the signed
31-bit token space returns EOVERFLOW, and existing references remain usable.
Tunix preserves these generation-qualified references across PID/TID reuse.
[Linux CPU clock encoding and lookup](https://github.com/torvalds/linux/blob/v6.12/kernel/time/posix-cpu-timers.c)

Thread sampling uses the atomic bounded publication fast path. A contended reader
locks the thread briefly: an off-stack thread can be sampled directly; an on-stack
thread receives a temporary migration pin before the reader releases the lock and
calls its owning CPU. Acquiring that pin while on-stack excludes a previously
detached migration. The callback samples with IF clear; pin release restores
scheduler eligibility.

The caller holds a temporary task lease, and no registry or
clock-table lock spans the RPC. No lock or shared increment was added to hot mode
transitions. Per-reference observation floors prevent backward returned values
from bounded cross-CPU clock skew or differently timed IRQ attribution. This does
not improve clock accuracy or remove the VM host-descheduling limitation.

Native syscall 549 (`TU_CLOCK_REFERENCE`) provides current identity copyout and
checked identity lookup (`include/tunix/cpu_clock.h`). Lookup returns the clock ID
in the syscall result, so failed input copy cannot leave a partially published
output handle. All temporary pins retire before `clock_gettime/getres` copyout.

## Validation

`make -j2 test-process-info` and `test-process-info-uefi` boot two KVM CPUs
sequentially with production kernel settings and 512 MiB of guest RAM
(the 128 MiB smoke-runner default cannot load this UEFI payload)
and opt-in init probes: invalid version, identity, monotonic execution, system
statistics, multiple batches across twenty concurrent children, collection and
capability-mode self-only access for both ABI versions. V2 additionally exercises
user/syscall/sleep attribution, two worker threads and retained exit totals,
CPU mode validity, demand faults, COW, PROT_NONE, shared aliases, unmap, zombie
counters and successful exec preservation. Normal builds do not run those probes.

`test-userspace` also runs them. `make test-execution-account` checks active and
completed intervals, nested IRQ mode changes, inactive periods and concurrent
publication under sanitizers.

Kernel VM self-tests check explicit MMIO versus
DMA RAM classification and borrowed/closed terminal RSS. `make test`
includes it and region-index byte-total checks against a randomized interval oracle.
Scheduler changes additionally require the host-appropriate service-execution
hardware, AUTO and masked-fallback runs described in AGENTS.md.

Initial-layer validation (commit `993b357`) on the AMD development host:
production `test-process-info`, the host
suite, and required MWAITX/AUTO/explicitly masked service-execution profiles passed.
The required MWAITX run qualified common TSC and recorded 1165 worker hardware
attempts, 98 dispatcher hardware attempts and zero PAUSE fallbacks. These are
functional results, not a scheduler-overhead benchmark or native N100 qualification.

Stage #2 validation on the AMD host passed the host suite, production BIOS and
OVMF observation tests, four-CPU `test-userspace`, and sequential required
MWAITX/AUTO/masked-fallback service execution. Required MWAITX qualified common
TSC and recorded 1423 worker hardware attempts, 173 dispatcher attempts and zero
PAUSE fallbacks. AUTO also used hardware waits; masking both wait extensions
produced zero hardware attempts and exercised PAUSE/park fallback. Logs are
`build/stage2-{host,production,production-uefi,userspace,service-mwaitx,service-auto,service-masked}.log`.
These checks include actual GPR-only kernel builds and sanitizer publication
coverage. They do not establish overhead, steal-time correction or new physical
N100 qualification.

POSIX accounting validation additionally covers native usage request validation,
current-thread versus process CPU clocks, timeval/tick conversion, wait-copyout
rollback, exact descendant rollup, concurrent collectors, stopped/nonblocking
waits, adoption, and SIGCHLD ignore/SA_NOCLDWAIT. These tests run inside the existing
production process-info targets and self-test userspace startup. The scheduler
self-tests force the production sampling RPC on every online CPU, independently
of whether natural publication contention occurs. `test-libc-usage` compiles the
actual libc implementation against Tunix headers and supplies host mocks for
boundary/overflow/error tests under ASan/UBSan; it is included in `make test`.

The stages 1–3 accounting delivery passed on the AMD Ryzen 9 9950X: full host
suite, production BIOS/OVMF process-info tests, and sequential required MWAITX,
AUTO and masked-fallback service execution. The required run qualified common
TSC and recorded 1594 worker hardware attempts, 215 dispatcher attempts and zero
PAUSE fallbacks. AUTO used hardware waits; the masked profile exposed neither
wait extension and used PAUSE/park fallback. Logs are
`build/posix-{host-suite,production,production-uefi,service-mwaitx,service-auto,service-masked}.log`.
This is functional emulator qualification, not overhead or physical N100 evidence.

Clock-reference validation passed on the 9950X: production BIOS and OVMF,
full host suite, required MWAITX/AUTO/masked service execution, and masked
service execution under FIFO and shared-LLC EEVDF. The tests cover immediate
pthread lookup during startup, dead/reused identities, non-leader exec replacing
the leader TID, inherited process clocks, permission loss and capability entry.
Scheduler tests force local/remote sampling with affinity changes. Host policy
tests cover table exhaustion, token overflow, fork snapshots and observation
floors. Required MWAITX recorded 1869 worker/220 dispatcher hardware attempts
with zero PAUSE fallbacks. Logs are `build/clock4-*.log`.

The first OVMF run with CPU-PM enabled stalled before kernel entry; its log is
`build/clock4-production-uefi-cpu-pm-stall.log`. The successful UEFI run used
masked wait extensions with CPU-PM disabled. BIOS service profiles separately qualify
MWAITX. These are functional checks, not performance or physical-hardware results.

## Native commands

`ps` uses the v3 metadata and POSIX-style selection/formatting described below.
`top` continues to consume the native v2 measurements.

| Invocation or option | Behavior |
| --- | --- |
| `top` on a terminal | Start the [interactive display](terminal-screen.md). |
| `top` with redirected output | Print one batch after a one-second measurement interval. Batch output contains no interactive escapes. |
| `top -b -n 3 -d 1` | Print three CPU-sorted snapshots one second apart. |
| `-p PID` | Filter to that process. |

CPU percentage uses user and kernel deltas for the same incarnation. One busy
CPU counts as 100%; a multithreaded process can exceed it. A dash indicates a
new or unavailable sample. Delays accept 1–3,600 whole seconds. Counts and PID
selectors accept 1–1,000,000. Unsupported options exit with status 2.

Snapshots are bounded to 4096 records and fail explicitly on overflow. Incarnation
matching uses a sorted linear merge; rendering sorts by CPU percentage with PID
as a tie-breaker. Both tools are embedded and installed into newly created ext2
root images; existing persistent images must be updated explicitly. The production
observation tests exec both tools, check columns and repeated samples, and reject
an invalid zero sample count. These utilities do not claim POSIX conformance.

## V3 metadata and POSIX-style ps

Observation ABI v3 adds stable controlling-terminal device identity and basename,
UTC creation time when the boot RTC is available, neutral niceness, a bounded
runnable/sleeping sample, and an installed-image argument snapshot. It leaves v1
and v2 sizes, strides, validity and query behavior unchanged. The initial terminal
is device 1 (`tty0`); PTY N uses device N+2 with name `pts/N`. These IDs do not
recycle during a boot; authority generations are not device identities.

Process metadata is charged with the process object. Arguments hold at most 511
bytes plus NUL, joining argv with spaces, with an explicit truncation bit. Empty
arguments and quoting cannot be reconstructed from this display snapshot. It
never includes envp, follows fork, changes only at successful exec, and is also
initialized for controlled services and init. Later writes to user argv do not
change it.

Access is allowed to self, effective UID 0, or a caller whose effective
UID matches all three target user IDs when the target is not a secure exec.
Image/credential checks precede disclosure under the existing locks. Other callers
receive no argument bytes or validity bit; basic process metadata retains its
existing visibility. Capability mode still permits only an explicit self query.

Runnable evidence scans at most 32 task nodes under membership protection, using
published scheduler states without adding hot accounting counters. One runnable
witness suffices; an incomplete all-sleeping scan stays unknown. Lifecycle stop,
exit and zombie states take precedence in the utility. User scheduling currently
has neutral nice 0 and no nice-changing syscall. EEVDF does not supply a static
POSIX priority number: PRI, flags, kernel addresses and wait channels display `-`
rather than fabricated values or kernel pointers.

### POSIX ps selection and output

`ps` defaults to matching its effective UID and controlling-terminal identity;
without a controlling terminal it matches other terminal-less processes of that
UID. `-A`/`-e` selects all, `-a` terminal-associated non-session-leaders, and `-d`
non-session-leaders. Repeatable list selectors are combined by union: `-p` PIDs,
`-g` session IDs (not process groups), `-G` real groups, `-u` effective users,
`-U` real users, and `-t` terminal basenames or `/dev/` names. Account names use
libc's current account database; unknown output names fall back to numeric IDs.
Lists accept comma/blank separators, with at most 256 total selector entries.

Default columns are PID, TT, TIME and COMMAND. `-f` adds user, parent, lifetime
CPU percentage, UTC start and arguments; `-l` adds state, memory and scheduling
columns. Repeatable `-o` accepts up to 32 fields, custom headers up to 127 bytes,
and empty headers; all-empty headers suppress the header line. After `=`, the
remainder of that single argument is the header, so use separate `-o` arguments
for additional columns.

Supported fields are `ruser,user,rgroup,group,pid,ppid,
pgid,pcpu,vsz,nice,etime,time,tty,comm,args`, plus `sid,uid,gid,rss,stat,nlwp,pri,
addr,wchan,flags,stime`. `uid`/`gid` are effective numeric IDs. VSZ/RSS are KiB,
TIME is cumulative user+kernel time, ELAPSED is wall time since creation, and
%CPU is lifetime average with one CPU equal to 100%; top retains interval deltas.
Unavailable values show `-`, absent terminals `?`, denied arguments `[basename]`,
and truncated arguments end in `...`. All displayed untrusted bytes are sanitized.

Exit statuses are 0 for selected output, 1 for no selected rows or runtime/output
failure, and 2 for invalid options. Snapshots remain bounded to 4096 processes.
This is the documented POSIX-oriented subset, not full utility conformance:
`-n` namelist files, locale-dependent/multibyte rendering, historical BSD syntax,
and configurable scheduler niceness/priority remain unsupported. Dates are UTC.
The [POSIX ps specification](https://pubs.opengroup.org/onlinepubs/9799919799/utilities/ps.html)
is the interface reference; no procfs or Linux procps dependency was introduced.

`test-ps` exercises the production parser/selection/rendering under sanitizers.
Production process-info tests cover all observation ABI versions, argument
privacy, fork inheritance, successful/failed exec snapshots, truncation, actual
ps selection/header/argv output, no-match/error statuses, and existing top samples.

Stages 5–7 passed on the Ryzen 9 9950X with `-j32` builds and sequential two-vCPU
KVM runs: full `make test`, final `test-ps`, production `test-process-info` and
`test-process-info-uefi` with wait extensions masked, plus `test-top USER_TEST_CPU_PM=1`.
Service execution passed required MWAITX (1592 worker/179 dispatcher hardware
attempts, zero pauses), AUTO (1493/260, zero pauses), and AUTO with both wait
extensions masked (zero hardware attempts, 2134 pauses, 411 worker/121 dispatcher
parks). Logs are `build/posix57-{host,ps-final,production-final,production-uefi,
service-mwaitx,service-auto,service-masked,top}.log`. These are functional emulator
results, not overhead benchmarks or new physical-hardware qualification.

## Nonresident owned mappings (v4)

`tunix_process_query_v4` keeps v3 metadata and adds `paged_bytes`, valid with
`TU_PROCESS_PAGED_VALID`. It counts owned nonpresent PTE aliases, including tokens
backed by resident RAM after a peer refault. Shared/fork aliases are counted per
space, not as unique compressed physical storage. `top` shows PAGED-KiB and a
separate global compressed-pool summary; [owned pages](vm-pages.md) explains the
physical/logical accounting. V1/v2/v3 layouts and validity rules are unchanged.

### htop

The demo includes htop 3.5.3 with the wide ncurses ABI. The guest fixture checks
UTF-8 process names and ncurses input, combining marks and wide columns through
a PTY. The local console supports a subset of [single-column Unicode glyphs](terminal-screen.md). Htop reads process rows
in v3 batches. Per-process CPU percentages compare scheduled time across two
samples of the same incarnation.

Each logical CPU meter uses deltas of the v2
user, kernel, IRQ and idle counters. RSS is resident mapped RAM. The memory
meter reports used as managed RAM minus estimated available RAM. File and block
cache occupy their own buf/cache segment. Load averages,
disk swap accounting and priority changes have no native htop backend. Signal
delivery uses the caller's ordinary process permissions.

On the 9950X, `make -j32 test-htop` builds a disposable guest and runs the
monitor with UID 1000 on a PTY. It exercises resize, CPU sort and filtering and
reports aggregate child CPU time for five refreshes each of top and htop.
The guest serial and CPU placement report are under `build/ports-vm/sdk-results`.
In a four-vCPU demo guest, a single busy thread with a touched 32 MiB array
showed 99.9–100.0% CPU and 33,072 KiB resident in htop.
## Workload observation

`<tunix/workload.h>` exposes launch-group identity and CPU time. It uses
the existing process CPU timelines and keeps scheduler dispatch and mode
transitions free of new accounting writes.

| Operation | Contract |
| --- | --- |
| `tunix_workload_sample` | Select by PID, or zero for the caller. Returns the group ID, parent ID, type, owner UID, signed service role, direct member count and a page of user/kernel time. The owner UID is the launch account. A system or service workload is root-observable. |
| Continuation | Initialize a request with version, size and PID. While `more` is set, preserve the returned cursor, process incarnation, group ID and revision. Sum CPU time across successful pages. The first page includes CPU time already charged by departed members. |
| Membership changes | `EAGAIN` invalidates the sample. Restart at the first page after an in-progress edit or revision change. A vanished selector returns `ESRCH`, and a different incarnation or workload returns `ESTALE`. A page samples its members independently. |
| Authority | The launch UID and root can observe a workload. Capability mode refuses group queries and application entry. Use the ordinary self CPU clock to measure a confined process. |
| Application entry | `tunix_workload_enter_app` enters a new group once per process with a single kernel-visible thread. A failed enrollment leaves the previous group in place. `workload run` calls the API before exec. |

An observation holds only a group pin and the current bounded page of process
pins. The group lock protects the list, accounting baselines and revision.
CPU reads and copyout run after unlocking. Fork publication takes an owning
reference to the selected workload. The last-thread reaper removes the member
and transfers its remaining CPU time before zombie publication.

Group records charge the task metadata budget. A selector, zombie, POSIX job
or child workload can retain a group. An empty group releases its charge and
parent reference when these pins retire. IDs are unique during the boot and
never derive from a PID or process-group number. The direct CPU counters
exclude IRQ time and separate each membership period at its sampled boundary.
