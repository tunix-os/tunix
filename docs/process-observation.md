# Process observation and accounting

The native v1/v2 interface in `include/tunix/process_info.h` supplies observational
records for future `ps` and `top`. It is available in production builds and does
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
UID. Capability-mode callers may select only their own PID. There is no command
argument, environment, path-to-cwd, or kernel-pointer disclosure in this ABI.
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
  kernel thread retirement as groundwork for thread clocks; there is no public
  per-thread enumeration or CPU-clock syscall yet. IRQ time is observable but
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
alias counts separately, so summed RSS is not unique physical memory. User CET
shadow pages, helper pages, borrowed terminal rings and trusted device DMA RAM
count; page tables, kernel stacks, unmapped cache pages and device registers do
not. The device provider explicitly marks DMA RAM at reservation; cache type
alone is not evidence of RAM. Activation/revocation maintains the MMIO subset
under exclusive VM topology ownership. A query takes that same topology lease
and performs constant-time reads; it never scans PTEs. Processes sharing one VM
report the same VM totals. Retired VMs have no RSS-valid bit; peak RSS and an
account retained across exec are not implemented.

## POSIX evolution and remaining statistics

Fixed-width IDs, byte units, monotonic nanoseconds, explicit validity and lifecycle
ownership allow future POSIX wrappers without adopting Linux `/proc` or BSD
`kinfo_proc` layouts. Version 1 requires its exact size; extending records requires
an explicit version negotiation/update while preserving v1 support.

Still needed for complete POSIX-oriented accounting: child/waited usage,
getrusage/times/CPU clocks, peak resident usage, per-thread enumeration, runnable/sleeping state,
terminal device identity, and load averages. None is synthesized from a vaguely
similar counter. `ps`/`top` must initially label the supported measurements honestly
or wait for these extensions before offering their corresponding standard columns.

## Path to POSIX compatibility

The native enumeration ABI is a Tunix interface: POSIX specifies `ps` behavior,
not a process-table syscall or `top`. Keep this versioned transport independent
of libc's public POSIX structures. Compatibility wrappers must convert units and
check overflow rather than expose kernel layouts as `struct rusage` or `tms`.

1. V2 now attributes running intervals to user and kernel execution, with interrupts
   reported separately, and sums all threads, including already exited threads, in
   the process owner. Fork starts fresh counters; exec preserves them. Sleeping
   and stopped intervals contribute nothing. These counters, rather than v1
   scheduled time, become the source for standard CPU-time interfaces.
2. Retain final usage through the zombie lifetime. On successful wait/reap,
   transfer a child's own and already-waited descendant usage to its parent's
   children account exactly once. Failed copyout, competing waiters, reparenting
   and automatic collection need explicit tests; observing a zombie must not
   transfer usage. This supplies `getrusage(RUSAGE_SELF/RUSAGE_CHILDREN)` user and
   system time and the child fields of `times()`.
3. Add libc `getrusage()`, `times()` and `_SC_CLK_TCK`, converting nanoseconds to
   the documented clock-tick unit. Define the arbitrary elapsed-time origin of
   `times()` separately from CPU time. Implement process/thread CPU clocks and
   their resolution, and `clock()` with its `CLOCKS_PER_SEC` conversion. Thread
   clocks require retained thread identity and safe lookup across thread exit;
   a process-wide counter is not an acceptable substitute.
4. V2 tracks actual resident RAM separately from VA reservations, mapped device
   memory and resource-budget charges. Count resident COW/shared mappings in
   each address space that maps them. Summing RSS is not unique physical usage. POSIX's required `getrusage` fields are user/system time;
   additional memory fields and their units need an explicit compatibility
   contract rather than assuming Linux's KiB convention is universal.
5. Implement the selected POSIX `ps` options and output rules on the native
   snapshot API: identity/credential selection, controlling-terminal selection,
   format selection and CPU time. Default selection needs effective UID and an
   actual terminal identity, not merely a terminal-presence bit. Separate stable
   process identity from PID reuse, escape untrusted names, and distinguish
   missing measurements from zero. Realtime start dates require a defined
   monotonic-to-realtime conversion. Declare any remaining option limitations.

Validation must include busy versus sleeping threads, thread exit, fork/exec,
wait rollback and descendant rollup, PID reuse, counter conversion/overflow,
page faults, COW, shared mappings, protection changes and unmap. Production
builds must exercise the same accounting as self-test builds. These are future
compatibility requirements, not a claim that the current ABI is POSIX compliant.

Reference contracts: [POSIX getrusage](https://pubs.opengroup.org/onlinepubs/9799919799/functions/getrusage.html),
[POSIX times](https://pubs.opengroup.org/onlinepubs/9799919799/functions/times.html),
and [POSIX ps](https://pubs.opengroup.org/onlinepubs/9799919799/utilities/ps.html).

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
publication under sanitizers. Kernel VM self-tests check explicit MMIO versus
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

## Native commands

`ps` (or `ps -A`/`ps -e`) lists all visible processes. `ps -p PID` selects one.
Columns show PID, PPID, effective UID, lifecycle, accumulated user+kernel CPU
milliseconds, resident KiB and a sanitized executable basename. This initial
native default differs from POSIX terminal/effective-UID selection; full format
and selection options remain on the compatibility roadmap.

`top -b -n 3 -d 1` prints three CPU-sorted snapshots one second apart. On redirected output, bare `top` prints one batch after a one-second measurement
interval. On a terminal it now starts interactive mode. `-p PID` filters rows.
CPU percentage uses user+kernel deltas matched by incarnation, with 100% meaning
one CPU; multithreaded processes may exceed 100%. New or unavailable samples show
`-`, not zero. Batch mode emits no interactive escape sequences. See
[terminal screen](terminal-screen.md) for interactive controls and restoration.
Delay accepts integer seconds 1..3600; counts and PID selectors
accept positive integers up to 1000000. Unsupported options return status 2.

Snapshots are bounded to 4096 records and fail explicitly on overflow. Incarnation
matching uses a sorted linear merge; rendering sorts by CPU percentage with PID
as a tie-breaker. Both tools are embedded and installed into newly created ext2
root images; existing persistent images must be updated explicitly. The production
observation tests exec both tools, check columns and repeated samples, and reject
an invalid zero sample count. These utilities do not claim POSIX conformance.
