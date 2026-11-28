# Thread CPU affinity

Tunix's native `TU_THREAD_AFFINITY` operation and libc
`pthread_setaffinity_np` / `pthread_getaffinity_np` select eligible CPUs for
threads in the calling process. They do not reserve CPUs or change scheduler
priority. These are native extensions, not POSIX-standard affinity interfaces.

Each process has an immutable allowed-CPU ceiling, initially all online CPUs.
Each thread's nonempty affinity mask must be a subset. Creating a thread or
forking copies the creator's current mask; fork preserves the process ceiling,
so a child may subsequently broaden its mask within that ceiling. Exec retains
both. Controlled service launch starts with the inherited process ceiling.
There is currently no userspace operation to change the ceiling.

Normal userspace services and drivers leave their inherited eligible CPU masks
unchanged. Logical owner IDs identify worker threads, not dedicated cores.
Fixed NIC/network worker affinity is confined to `NETWORK_BENCHMARK=1` for
controlled comparisons; production placement and load balancing belong to the
scheduler. PTY owners and the kernel PTY retirement worker are also migratable;
a pair receives no dedicated CPU or thread. Kernel CPU-local IRQ/timer work
remains a separate hardware contract.

## Native contract

`include/tunix/affinity.h` defines a fixed 40-byte request. GET returns the mask
and ceiling; SET requires a nonzero mask and a zero `allowed` field. CPU bits
outside the ceiling are rejected, not silently intersected. These original operations address CPUs 0 through 63. GET_WORDS and SET_WORDS
accept a user buffer of 64-bit words. GET_WORDS requires room for the full CPU
inventory and returns the bytes copied. SET_WORDS zero-extends short masks and
reads through the last possible CPU word. Process ceilings and fork/clone
inheritance use the full bitmap. Production CPU-local scheduling sizes admission from MADT discovery. A 65-vCPU KVM guest exercised the high affinity word, scheduled the calling
userspace thread on logical CPU 64, and restored its original mask.
`make -j32 test-wide-smp` repeats the RDTSCP placement check. Experimental shared
scheduling still restricts admission to 64 CPUs. CPU-local profiling and self-test builds use the discovered inventory.

An all-zero target selects the caller. Other targets require PID, TID, process
generation and kernel-thread incarnation. This reuses the existing **identity
record**, not CPU-clock permissions or clock-reference tokens. Even root cannot
target another process through this initial API. A pinned registry reference
keeps task and kernel-thread storage alive through the operation. Stale targets
return ESRCH; malformed identities return EINVAL; foreign processes return EPERM.

No user copy occurs with scheduler or task-membership locks held. SET completes
its checked input copy before mutation and has no output copy. GET is a snapshot
that a concurrent writer may supersede. Placement changes use the scheduler's
normal handoff: executing stacks never move, and timed waiters retire their old
CPU's timer before migration. A concurrent target exit may follow a successful
update; success does not promise the thread will execute again.

## Libc contract

`<sched.h>` supplies `cpu_set_t`, `CPU_SETSIZE=64`, and CPU_ZERO/SET/CLR/ISSET/
COUNT/EQUAL helpers. The pthread wrappers also accept CPU_ALLOC buffers with a positive whole-word
length and clear trailing caller words on GET. They return errno values directly and preserve `errno`.
Opaque pthread handles resolve through the libc registry; temporary references
prevent join/detach from reclaiming identity storage during resolution. A newly
created thread publishes its kernel identity before another thread uses it.

`make test-userspace USER_TEST_CPU_PM=1` on the AMD host checks actual RDTSCP CPU
placement, sleeping-sibling migration, thread/fork inheritance, distinct ceiling,
stale generations, foreign-process refusal, malformed requests and invalid
masks. Affinity readback alone is not placement or performance evidence.

## Future process management

The approved future `taskset` policy permits a UID to manage its own processes
and root to manage any process. It is not implemented yet. Before adding it,
define real/effective/saved-UID matching and credential-transition rules while
preserving capability confinement and delegated CPU ceilings. Explicit bounded
supervisor delegation can provide service placement separately. Neither clock
observation authority nor knowing a numeric PID grants scheduling authority.

## Kernel worker placement

Ordinary kernel workers use the default `thread::create` CPU argument, which
permits all online CPUs. An explicit CPU sets singleton affinity, not just a
startup hint. The special `Thread::worker` flag identifies CPU-local deferred
consumers; it does not describe all driver/background threads.

| Worker | Placement and ownership |
| --- | --- |
| PS/2 transport | Scheduler-managed; IRQ and worker exchange scan codes under the input spinlock, then publish normalized keys to input-srv. |
| AHCI port worker | Scheduler-managed; port ledger/mutex and controller publication lock retain ownership. |
| xHCI runtime | Scheduler-managed; one consumer per controller owns command/event/transfer rings. IRQ only acknowledges and wakes. |
| NVMe I/O worker | Scheduler-managed; `Queue&`/queue ID selects rings and ledgers. MSI-X target CPU and submitter-CPU lane selection remain independent. |
| ACPI GPE/notification workers | Scheduler-managed; preserve separate queues, callback order and interpreter locks. IRQ install/uninstall still requires BSP control. |
| Kernel-log notifier | Scheduler-managed; samples atomic ends of all rings. CPU-local capture does not require a CPU-local notifier. |
| Task/process reapers | Scheduler-managed; context pointers select locked retirement shards. CPU-0 bootstrap broadens its mask before entering the reaper loop. |
| Device cleanup and both IOMMU fault consumers | Scheduler-managed; explicit register synchronization and attribution epochs replace BSP-only exclusion. |
| Per-CPU deferred workers | Remain pinned: their deferred queue, scheduler wait state and callback execution ownership are CPU-local. |
| Entropy collector | Remains on its qualified CPU. Optional RDSEED/RDRAND selection is startup-CPU-specific; collection retries every 100 ms. |

An IRQ destination and a work consumer need not match. Wait/completion primitives
support cross-CPU wakeups and retire CPU-local timer ownership before migration.
One thread can own a hardware queue while moving between CPUs. AHCI and xHCI
acknowledge/flush their interrupt sources before waking consumers; otherwise a
remote consumer could start new work before the old IRQ's W1C writes complete.
NVMe worker/IRQ
colocation is a possible measured locality hint, not a correctness requirement.

### Narrow BSP control scopes

ACPI namespace and IOMMU initialization retain temporary BSP boot workers for
route construction and the boot continuation's scheduler pumping. They are not
permanent service assignments. Runtime route changes use
`thread::BspControlScope`, a sleepable, nestable execution scope:

- The effective kernel mask stays CPU 0 until the outermost scope exits.
- Concurrent affinity SET updates the requested mask without displacing the
  control operation. GET reports that request; scope exit applies the latest
  request instead of restoring a stale saved mask. Handoff remains asynchronous.
- Construct only in ordinary sleepable thread context, outside spinlocks. The
  scope performs no RPC while holding the thread/runqueue locks.

Device setup/activation, DMA allocation, mapping retirement, remapper completion
waits and device drain/reset run without permanent BSP affinity. Only message
route creation/retirement enters the BSP scope. Grant handler pointers publish
with release/acquire and retain backing through vector retirement. Interrupt
remapping uses the retained message target, never the setup worker's current CPU.

Power control similarly limits BSP execution to S5 preparation and final firmware
transition. Filesystem freeze/commit and controller shutdown keep scheduler-managed
placement. User IRQ control retains scoped BSP execution around its controller
operations. Neither scope pins an entire userspace service for its lifetime.

### Cross-CPU fault and register synchronization

A short controller hardware spinlock serializes bus-master enable against the
unit-failure latch. No device wait, IOMMU completion wait or RPC runs under it.
A fault can disable a device on another CPU without a later kernel enable
ignoring that latch. Per-grant transition mutexes still protect independent DMA retirement;
one stuck device does not own every controller's worker.

Each engine has a short IRQ-safe lock for fault mask/rearm registers, including
AMD-Vi control-register read/modify/write. Fault intake has a nonrecycled epoch:
a drain clears the active-attribution latch only if no newer IRQ/drain began.
Both consumers recheck hardware pending state and the active latch after rearm,
so an older drain cannot erase a newer notification. AMD event-head publication
is atomic for completion/fault-pending readers; log removal and requester
attribution retain their separate serialized consumer.

These locks affect control/fault paths; they add no shared lock to ordinary NIC
packet processing. IOMMU fault IRQ destinations remain unchanged. Backing stays
retained on uncertain retirement and unit failure retains existing containment.

### Migration qualification

`WORKER_MIGRATION_TEST=1` is an opt-in diagnostic build. At entry, affected
production workers check their unrestricted mask, execute a real timed sleep on
CPU 0, move to the last online CPU, restore the unrestricted mask and enter the
normal loop. It emits `worker-migration` completion records. CPU-local deferred
workers and the qualified entropy collector are excluded. Ordinary builds compile
the probe away; this is not runtime placement policy or a performance benchmark.

The scheduler self-test also holds nested BSP scopes while a sibling changes the
requested affinity, verifies continued BSP execution, and checks restoration and
actual execution on the requested CPU after the outer scope exits.
`test-iommu-fault-intake` covers overlapping IRQ/drain epochs and stale completion.

Run PS/2 and USB shell/unplug tests, AHCI/ext2-root and NVMe completion/fault/
shutdown tests, ACPI GPE/notification/EC and power tests, process retirement/usage
checks and the two-IOMMU NIC restart/fault matrix as applicable. Required, AUTO
and masked service execution qualify migration-related changes. Hardware and
emulator results must be reported separately; startup CPU samples alone do not
prove migration or performance.


The November 9 qualification used sequential KVM runs on the Ryzen host with
the migration probe enabled: Intel/AMD IOMMU NIC restart/containment profiles,
AHCI and NVMe completion/fault cases, virtual USB hub hotplug and shell input,
ACPI runtime events, power control and process retirement/accounting. Required
MWAITX, AUTO and masked service profiles passed; required execution recorded
hardware-helper attempts with no PAUSE fallback. FIFO and shared scheduler
variants received compile/instruction-audit coverage, not equivalent runtime
qualification. Compact run metadata is in `build/worker-validation.json`.

One initial ACPI UEFI launch timed out before any kernel output. An unchanged
image replay and the full target retry passed; the initial cause remains
unresolved. Native N100 coverage independently passed worker handoff, USB
typing, ext2-backed HTTP transfer and clean reboot/checksum readback. See
[N100 hardware](n100-hardware.md#scheduler-managed-kernel-workers-2026-11-09).
Virtual USB hotplug tests do not imply a physical unplug/replug test.

An untimed wait normally retains its migration pin through resumed cleanup.
The CPU-local EEVDF `kern.sched.idle_wake` experiment may release that single
pin under the thread lock after removal from the wait queue. The source stack
must already be retired, and the thread must have an allowed idle core in the
same known LLC. Mode 2 can select that core when the home logical CPU is idle
and a busy SMT sibling shares its physical core. The resumed waiter records
that its pin was already released.
Other pins, the on-stack wake race and timed callback/cancel ownership retain
their ordinary placement rules.
