# Initial design

tunix starts as a mostly monolithic, UNIX-like kernel written in freestanding
C++20 with GNU assembler `.S` files for x86-specific entry code. Keep process,
memory, filesystem, syscall, and IPC work in their respective kernel directories.
The userspace tree reserves init, libc, a shell, and services for the eventual
hybrid design. These components are comment-only stubs and are not functional.

The boot path is deliberately small: BIOS boots GRUB, GRUB loads
kernel ELF bytes from raw disk sectors using Multiboot2, assembly sets up long
mode, and C++ initializes memory, interrupt controllers, clocks and kernel
threads. Secondary CPUs join their own scheduler/idle loops. There is no
filesystem, general disk driver, userspace execution, or syscall implementation.

The bootstrap loads at physical 1 MiB and maps the first 1 GiB both at its
physical address and at `0xffffffff80000000 + physical`. A small low trampoline
installs a minimal GDT, switches to the high-half 16 KiB runtime stack, and calls
`kernel_main` using the x86_64 System V convention. C++ replaces these temporary
tables and discards the RAM identity map. Interrupts are enabled after controller
and handler setup. The kernel
uses GCC's kernel code model; SSE/MMX and the red zone remain disabled.

Avoid exceptions, RTTI, global constructors, and code requiring standard library
or compiler runtime helpers. Explicit heap allocation is available through
`kernel::memory::allocate`/`deallocate`; global `new`/`delete` are not installed.
The build links directly with `ld` and uses no host libc or libstdc++.

The console writes each message to both the 80-by-25 VGA text screen at physical
address `0xb8000` and the COM1 debug port. The VGA console clears the screen at
initialization and supports newlines, carriage returns, wrapping, and scrolling.
The Multiboot2 header declares EGA text support and requires a console using its
[console flags tag](https://www.gnu.org/software/grub/manual/multiboot2/html_node/Console-header-tags.html).
The BIOS/GRUB boot path supplies text mode; the kernel writes its mapped video
memory directly from long mode.

## Interrupt foundation

Long mode still requires a GDT and IDT. The bootstrap GDT gets us into long
mode; `descriptors.cpp` installs the runtime GDT, reloads the segment registers,
loads TR with a 64-bit TSS, and clears LDTR. An LDT is unnecessary for native
64-bit processes; future TLS uses FS/GS bases, not per-process LDT segments.
Paging provides address-space isolation. The descriptor/interrupt formats follow
the [AMD system-programming manual](https://docs.amd.com/v/u/en-US/24593_3.44_APM_Vol2).

The runtime selectors are kernel code `0x08`, kernel data `0x10`, user data
`0x1b`, user code `0x23`, and TSS `0x28`. User data immediately precedes user
code to accommodate a future SYSRET layout. These user descriptors reserve the
layout; userspace execution and syscall entry are not implemented. The TSS is
104 bytes with a two-slot GDT descriptor. It supplies RSP0 and three distinct
16 KiB emergency stacks: IST1 for double fault, IST2 for NMI, and IST3 for machine
check. Each has an unmapped guard page once protected paging is active. An I/O
bitmap offset beyond the TSS limit denies user I/O with IOPL=0. The TSS does not
perform hardware task switching in 64-bit mode.

All 256 IDT entries are present, DPL0 interrupt gates. Assembly normalizes
hardware error codes, saves all general-purpose registers and an early CR2
snapshot, clears DF, aligns the stack for SysV C++, and restores state with
IRETQ. Stage 3 also saves the enabled FP/vector state before calling C++ and
restores it at interrupt return. `InterruptFrame` in `kernel/interrupts.hpp` describes
the assembly layout. Callers may register handlers for vectors 32..255 with IF
clear; device handlers clear their source and the APIC core owns EOI. Handlers
must not enable nested interrupts. Unhandled vectors and exceptions print
a diagnostic and halt. NMI/machine-check handlers are currently fatal except
for precisely identified software probes during the boot self-test.

The kernel masks/remaps the legacy PIC, masks unowned I/O APIC routes, then
initializes each local APIC before enabling IF. Real self-IPIs, LAPIC timers,
and HPET/PIT sources now exercise hardware delivery. Each online CPU owns its
GDT/TSS/IST stacks, dispatch state, timer queue, and scheduler.
Userspace requires updating RSP0 on task switches, an audited GS/per-CPU entry
protocol, and user-return validation. The current dispatcher refuses user-CS
frames. Recoverable/nested NMI handling and arbitrary exception recovery remain
future work; the fatal IST handlers do not attempt either.

`make smoke` requires memory initialization, interrupt self-tests, and stage 1
firmware/deferred-work initialization to finish. Interrupt tests check GDTR/IDTR/TR/LDTR, every IDT gate, all
15 saved GPRs, RSP and flag restoration across INT/IRETQ, and stack switches for
NMI/machine-check software probes. These probes test their IDT paths, not real
hardware NMI or machine-check delivery. `make test-interrupts` additionally boots
isolated kernels that trigger a real double fault with an unusable stack, a
general-protection fault with a nonzero error code, UD2, and an unhandled vector.
The double-fault test requires the handler to verify that its frame is on IST1.

## Proposed interrupt and time subsystem

All five bring-up stages and minimal kernel threads are implemented within the
scope below. PCI/MSI, userspace, and power-management
extensions remain future work. The original design policy follows the current
implementation notes; it includes longer-term goals beyond this milestone.

### Implemented stage 1

`BootInfo` retains validated Multiboot ACPI tag views, preferring the new RSDP.
The standalone ACPI parser validates RSDP/root/table checksums and lengths,
uses bounded physical-copy callbacks, and copies MADT, FADT, and HPET metadata
into a kernel-owned `Platform`. It supports both RSDT and XSDT, 64-bit table
addresses, sparse local/x2APIC IDs, interrupt source overrides, local/global
NMI records, and the local-APIC address override. Unknown MADT records are
skipped by length. Duplicate resources, invalid records, inaccessible tables,
and capacity overflows fail discovery instead of publishing partial topology.
Boot limits are explicit: 256 processors, 32 I/O APICs, 64 NMI records, eight
HPET blocks, 256 root entries, and 256 KiB per table. I/O APIC pin counts and
HPET hardware capabilities are read by the controller/timer drivers.

Firmware copies use one private read-only/NX scratch page after identity
mapping is removed. Every containing page must be covered by reserved, ACPI
reclaimable, or NVS memory; overlapping usable RAM, unmapped holes, and legacy
device memory below 0xe0000 are rejected. Generic reserved memory is accepted
because SeaBIOS uses it for ACPI tables. Addresses must originate in firmware;
this API is not a device-probing interface. Existing direct-map cache types
are preserved; otherwise the temporary mapping is UC. Temporary tables are
reclaimed after copying. Firmware tables in usable RAM are unsupported until
they can be reserved before physical allocation begins.

The final 16 MiB of the borrowed mapping window is reserved for managed device
mappings and the scratch page. `map_device` allocates VA and UC/NX mappings;
`unmap_device` validates the complete extent and frees only VA/page tables,
never device frames. Public borrowed-map operations cannot modify these
private mappings. Firmware discovery remains a bootstrap operation. Mapping transactions now
serialize concurrent process-context callers on all CPUs; page-table invalidation
synchronizes with online APs before recycling frames or table pages.

The bootstrap `CpuLocal` owns the GDT/TSS, guarded emergency stacks, vector
handler table, interrupt depth, deferred queue, and CPUID capability metadata.
Kernel GS points to it, giving constant-time access without an APIC-ID lookup.
The IDT and entry stubs stay shared. CPUID records x2APIC, TSC-deadline, ARAT,
invariant TSC, RDTSCP, and any enumerated TSC frequency ratio; these are feature
reports, not validation of a clocksource or initialization of a controller.
User GS/SWAPGS is not exposed; AP startup is described below.

`irq_save`/`irq_restore` and `IrqGuard` preserve the prior IF state. They are
local interrupt exclusion, not SMP locks. Deferred work uses CPU-affine,
preallocated intrusive nodes: O(1) FIFO enqueue/take, coalesced duplicate
submissions, and a caller-supplied drain budget. Callbacks run outside the
queue's interrupt exclusion and may requeue themselves. Interrupt-context and
recursive drains are rejected. Nodes remain alive until queued/running work
finishes; remote producers and NMI callers are not supported. The queue has no
separate fixed-capacity allocation to overflow; each node supplies its own
storage, and a high-water counter records backlog.

Host sanitizer tests cover malformed ACPI/Multiboot input, reserved-memory
policy, 64-bit XSDT addressing, RSDT fallback, sparse topology, PM timer/HPET
metadata, and randomized deferred FIFO/coalescing. Boot tests cover managed
mapping ownership/OOM cleanup, guarded CPU-local descriptor state, nested
IF-clear guards, and deferred submission through a software ISR, including
budgeting, recursion rejection, and requeue. The later-stage tests also exercise real hardware IRQs and IF-enabled
restoration. QEMU PC/Q35, multiple CPUs, and HPET-disabled firmware are supported
boot configurations, including AP execution.

### Implemented stages 2–5 and kernel threads

The local APIC backend uses x2APIC MSRs when CPUID permits it, otherwise xAPIC
UC MMIO. Firmware-enabled x2APIC is never forcibly downgraded. Initialization
masks implemented LVT entries, configures local NMI wiring and error/spurious
vectors, resets TPR, and leaves EOI broadcasts enabled. Physical IPIs preserve
32-bit destinations in x2APIC mode; xAPIC rejects IDs above 255. Publication
before IPI delivery uses MFENCE/LFENCE, and self-IPIs use the dedicated x2APIC
register when applicable. The dispatcher identifies hardware delivery through
ISR state and owns EOI; spurious interrupts receive none. Unhandled hardware
vectors increment per-CPU counters; unhandled exceptions/software vectors still
halt with the existing diagnostic format. All I/O APIC sources are masked before
the first self-IPI test enables IF.

Clocks use HPET or the ACPI PM timer as a validated, advancing reference. Short
counters are extended under an IRQ-safe spinlock and serviced at most every
100 ms even when no software timer is pending. With a 64-bit reference, idle
CPUs need no maintenance tick. TSC calibration takes three samples, checks
variation and any enumerated crystal ratio, and requires invariant TSC for the
fast clocksource. Each CPU checks its measured rate and anchors its epoch to
the common reference. TSC reads use RDTSCP/LFENCE or a CPUID-serialized fallback;
conversion uses integer multiply/shift. Timestamps are monotonic on each CPU;
per-CPU epoch sampling has bounded uncertainty, so code requiring a shared
cross-CPU ordering uses `reference_now()`. Thread migration and stronger global
TSC synchronization are not implemented. CPU-local events use TSC deadline only
with a qualified TSC; otherwise they use a separately calibrated LAPIC countdown.
Only HLT idle is used; deep C-states and broadcast wakeups are not enabled.

`timer::Timer` is a CPU-affine, allocation-free indexed heap node. Each CPU has
128 timer slots; capacity failure is explicit. Arm/rearm is O(log n), and only
changes to the earliest deadline reprogram hardware. Hard IRQs enqueue at most
32 expired callbacks before scheduling follow-up delivery. Callbacks run in
deferred context, never on the hard-IRQ stack. Periodic timers advance from the
previous deadline and coalesce missed periods. Cancellation removes heap and
queued work; a claimed/executing callback makes cancellation return false until
the caller retries from process context. Deferred nodes acquire their executing
state before IRQ exclusion ends, closing the dequeue-to-callback lifetime gap.

I/O APIC register-window accesses are serialized. `irq::Route` separates a GSI
and logical source from its CPU-local vector; masked redirection updates publish
both destination and trigger/polarity configuration before unmasking. NMI GSIs
are reserved, and destinations above 255 are rejected until interrupt remapping
exists. Sources must be quiesced by their driver before migration or retirement.
A low-priority mailbox IPI synchronizes with pending device delivery. Old vectors
become EOI-only tombstones and are reserved for the same source for its lifetime;
returning affinity to a CPU reuses that source's reserved vector. There are 64
source descriptors; retired sources are not recycled in this milestone. Shared
PCI INTx action chains and MSI/MSI-X await PCI enumeration and suitable drivers.
The external test uses a level-triggered HPET comparator on Q35 (including a
controlled retrigger before clearing status) or an owned PIT one-shot on PC.

`thread::create`, `yield`, `sleep_until`, `finished`, and `reap` provide minimal
kernel threads. Stage 3 extends these with interrupt-return preemption and
extended state, described below. There are 64 thread slots, each with a guarded
32-KiB stack, and one local runnable queue/idle context per CPU. Context switching
preserves the SysV callee-saved registers, restores each thread's IF state through
its suspension path, and updates TSS.RSP0. Exited stacks are not reclaimable until
the scheduler has switched away. Stages 4–5 add concurrent creation/reclamation,
wait primitives, workers, and migration, described below. There is no userspace,
signal delivery, or isolated process address space yet. The build now permits SSE2 and floating-point code; every thread has
a separately allocated extended-state image.
Deferred callbacks must not yield or sleep. Idle uses a check-work/CLI/STI-HLT
sequence to avoid losing wakeups.

SMP starts up to 16 enabled CPUs with INIT/SIPI and explicit timeout failures.
Firmware IDs are mapped to dense CPU indices. A validated reserved page at
physical 0x8000 holds the temporary trampoline and handoff; a temporary CR3 below
4 GiB enters long mode before switching to the kernel's full physical CR3. The
trampoline's executable identity alias exists only during serialized AP startup;
it is removed and remotely invalidated afterwards. Each AP installs its own
GDT/TSS/GS, local APIC, clock event, timer queue, mailbox, and scheduler. Per-target
mailboxes serialize synchronous process-context calls; callbacks execute with
IF clear and cannot block, allocate, or make another cross-CPU call. Incoming
IPIs remain serviceable while a caller waits. There is no CPU hotplug/offline API.

Page-table mutations use independently locked virtual regions. Batched TLB IPIs invalidate
remote translations and acknowledge a generation before the writer releases old
frames or page tables. Shootdown waits hold no VM lock, and independent senders
can progress concurrently. Per-CPU frame caches and heap pools reduce shared
allocator traffic; CPUs waiting for VM region locks service incoming IPIs.

Boot self-tests verify real self-IPIs, one-shot/periodic/cancelled timers,
external delivery/EOI/masking/rearm, cooperative thread switching and sleep,
remote thread creation, AP-local timer callbacks, source migration/retirement,
remote timer cancellation racing expiry, and a populated remote TLB observing a
replacement physical frame. `make test-platform` covers PC/PIT, Q35/HPET-level,
HPET-absent PM timing with 5 GiB RAM, and a sparse six-CPU APIC topology. Host
sanitizer tests exercise heap ordering/removal/capacity and fixed-point conversion
in addition to the existing firmware/memory/deferred tests. Existing protection
and exception-fault tests remain required. QEMU TCG here does not expose x2APIC,
TSC-deadline, or invariant TSC, and /dev/kvm is unavailable: those optimized
backends are implemented but still require KVM or real-hardware validation.

### Process/thread foundations and preemption rules (stages 1–2)

Processes now own a stable PID, bounded name, address-space identity, thread
membership, and reference lifetime. `process::create_kernel()` creates a group
sharing the kernel address space; it does **not** provide isolation or ring 3.
The permanent kernel process owns ordinary kernel threads. There are initially
32 additional process slots and 64 thread slots. PIDs/TIDs increase across slot
reuse, rather than exposing a slot number as identity. A thread owns its guarded
stack, execution context, CPU affinity, sleep timer, and separate run-queue and
process-membership links. FIFO queue ordering is isolated in `FifoPolicy`;
state transitions, lifetime management, and context switching stay in the
scheduler. Processes retain membership until threads are reaped, including
retired threads awaiting collection.

Creation returns an owning reference. `retain`/`release` manage additional
references and require the caller already to own a live reference; IDs are not
currently a lookup API, and a stale raw pointer cannot be retained. A running
thread also has an execution reference. The scheduler drops that reference only
after switching off the stack and publishes retirement with release ordering.
`reap` consumes the sole remaining owning reference once timer callbacks are
quiescent. Thus outstanding remote references prevent reuse. A process is
retained by each member thread; `destroy` requires no members or additional
references and consumes the owning reference. Final reclamation is supported from process/boot context on any CPU. Lookup tables and RAII user-facing
handles can later wrap these lifetime rules without changing the scheduler.

`preempt::disable/enable` nest independently of IF. Spinlocks disable preemption
before attempting acquisition and restore it after release. `LockedIrq` also
preserves and masks IF for locks shared with hard IRQs. Neither lock is allowed
from NMI/IST; no blocking or context switch is allowed while holding a lock.
`can_block()` requires a running thread, IF set, and zero interrupt, deferred,
and preemption nesting. Yield and thread exit reject invalid contexts; sleep
returns failure. Counter underflow/overflow and interrupt-handler imbalance
always panic. The common dispatcher accounts for all interrupt entries,
including spurious interrupts and the IST probes.

`need_resched` is a local request; coalesced reschedule IPIs request it remotely. The outermost preemption enable,
restoration of IF, or an explicit `checkpoint()` services it only in safe thread
context. Stage 3 adds the outermost IRQ-return hook: a pending request schedules only
after EOI and nesting teardown, with saved IF set and no exclusion active. IST
returns never schedule. Scheduling clears a consumed request before dispatching
the next thread. The minimal quantum implementation is described below. Raw `enable_interrupts()` is reserved for
controlled boot, entry, and idle paths; ordinary code restores IF through the
IRQ-state API to retain the safe-boundary contract.

Clock epoch/TSC sampling is pinned. Bootstrap deferred drains are pinned; the
per-CPU workers added in stage 4 are schedulable and singleton-affine. Timer queues still
require local IRQ exclusion. IOAPIC control operations require BSP process/boot
context and exclude local scheduling across the entire operation, including
gaps between migration RPCs. Synchronous RPC rejects callers holding spinlocks
or preemption exclusions, then pins its own caller while temporarily enabling
IF; same-CPU callbacks use the same nonblocking interrupt-context contract as
remote callbacks. RPC producer locks never protect anything its interrupt
handler needs. Stage 5 lifts the BSP/IF-clear allocation restriction using
concurrent heap/VM/physical allocation and IPI-serviceable VM lock acquisition.
Memory operations reject IRQ, deferred-callback, and caller-held spinlock or
preemption-exclusion contexts. Their original IF state is restored.


Boot tests exercise process grouping and membership, stable identities across
reuse, references preventing process/thread reclamation, remote retain/release,
nested preemption guards and IRQ guards, spinlock pinning, unsafe sleep/RPC
rejection, pending requests from a software interrupt, and cooperative handoff
at the final safe boundary. Existing multi-CPU timer, IRQ, and TLB tests continue
to run with the new rules.

### Stage 3: preemptive contexts and enabled FP/SIMD

Ordinary kernel C++ now compiles with `-msse2 -mfpmath=sse`; MMX/x87 are no longer
prohibited, and CPUID-gated assembly exercises AVX/AVX2 and optional AVX-512.
Do not raise the global compiler architecture to AVX: boot and fallback paths
must run before XCR0 is configured and on the diagnostic FXSAVE path. State
initialization is compiled with `-mgeneral-regs-only`, and the save/restore and
entry boundaries are assembly. BSP/AP boot establishes CR0.MP/NE, clears EM/TS,
sets CR4.OSFXSR/OSXMMEXCPT, and initializes FCW/MXCSR before calling C++.

The execution baselines remain Zen 1 and Skylake. The BSP selects a CPUID-based
state configuration and every AP validates that configuration and the exact
component layout before installing its IDT or becoming online. A weaker AP
fails admission rather than silently corrupting contexts. There is no dynamic
heterogeneous capability intersection or hotplug renegotiation yet. This is a
common enabled-state contract; a future userspace capability API must also
account for individual instruction feature bits and allowed CPUs.

Each thread owns a CPUID-sized, page-backed, 64-byte-aligned standard-format
image, separate from its guarded 32-KiB stack. Each CPU's boot/idle context also
owns an image. All switches eagerly save and restore extended state; no CR0.TS
lazy ownership or #NM handoff is used. The backend prefers XSAVEOPT64/XRSTOR64,
then XSAVE64/XRSTOR64, with FXSAVE64/FXRSTOR64 as the legacy/testing fallback.
Images begin with initialized FCW, MXCSR, zeroed data, and a valid standard
header. XSAVEOPT is used only on persistent initialized context images.

Enabled XCR0 state is limited to x87/MMX and SSE, plus AVX YMM upper halves when
supported, and all three AVX-512 opmask/ZMM components when both CPUID AVX-512F
and the complete dependent state set are available. SSE through SSE4.2 share
XMM/MXCSR state; AVX2 adds no component beyond AVX. AVX-512 is optional and is
never inferred from the Skylake name. MPX, PKRU, AMX, supervisor state, and
compacted XSAVEC/XSAVES layouts are not enabled. Component offsets, sizes,
overlap, supervisor flags, and the total size are validated. The current
explicit image limit is 4096 bytes, sufficient for the selected architectural
components; unexpected larger layouts fail instead of overrunning storage.

Every interrupt entry saves the complete enabled state in a 64-byte-aligned
image on its current stack **before any C++ handler runs**. Transient images use
full XSAVE, with the header cleared, so modified-state optimization can never
reuse unrelated stack contents. The handler receives a clean FP environment;
on return, the interrupted environment is restored. Nested IRQ and IST entries
get separate images on their respective stacks. Thus compiler-generated SIMD,
x87 use, and different per-thread rounding modes are safe across interrupts.
This deliberately pays the full state-save cost on interrupt entry; narrowing
that cost would require a more restrictive handler SIMD contract.

After dispatch has issued EOI and dropped interrupt nesting, the assembly return
path calls the scheduler with IF still clear. With a pending request, saved IF
set, no preemption or IRQ nesting, and a normal kernel-thread stack, the
scheduler suspends that continuation through the existing callee-saved-register
switch. Its complete GPR/IRET frame and interrupt xstate image remain on its own
stack. On resumption it returns through the same assembly epilogue. Exceptions
on IST, NMI, and machine-check returns never schedule. TSS.RSP0 follows the
selected thread, and all processes still share the kernel CR3; isolated address
spaces and userspace entry remain later work.

To exercise actual asynchronous switching, the timer core now includes a fixed
5-ms thread quantum in the minimum of software-timer and clock-maintenance
deadlines. Expiration requests rescheduling directly in the hard IRQ, independently
of deferred callbacks. If preemption is excluded, the request remains pending
until the exclusion ends; an expired quantum does not produce an interrupt
storm. Each dispatch starts a fresh quantum when runnable work competes; a sole
runnable thread and idle CPU have no scheduler tick. Wakeups request immediate
scheduling. FIFO ordering remains the policy; stages 4–5 add the synchronization
and migration mechanisms below.

The switch also preserves FS base and inactive user GS base. FSGSBASE handles FS
when enumerated/enabled; otherwise MSRs are used. IA32_KERNEL_GS_BASE preserves
the inactive GS value, while active kernel GS always identifies the local CPU.
No ring-3 SWAPGS entry is exposed yet. Future syscall/user entry must protect the
user's FP state before C++ and handle SWAPGS/NMI and user-controlled bases without
pointer-sign heuristics. Kernel threads may use FP/SIMD directly under the current
full-save contract; sharing a user's live register state with kernel code on a
future syscall path will require an explicit ownership scope or entry save.

MONITOR/MWAIT and MONITORX/MWAITX remain optional idle-policy work, not context
save mechanisms. HLT remains the idle backend. Enabling deeper states requires
monitor/arm/recheck ordering and proven clock-event/broadcast wakeup behavior;
MWAITX's timeout is not substituted for APIC scheduling events.

`make test-xstate` boots Skylake and EPYC models, plain XSAVE/MSR overrides, and
FXSAVE/MSR overrides. Two threads per CPU run non-yielding rendezvous loops with
live, distinct x87/MMX, XMM, YMM and (when exposed) ZMM/opmask patterns. They
finish only through timer preemption. Tests compare architectural component
contents and FP controls, verify TLS and GPR preservation, and deliberately
clobber FP/SIMD state in nested C++ interrupt handlers. Separate compiler-generated
SSE2 arithmetic crosses yield and sleep calls. A real timer expiration inside a
preemption exclusion must remain pending until the guard ends. Host tests cover
AVX-512 dependency selection and malformed layouts. FXSAVE reserved bytes and
vendor-dependent legacy instruction/data-pointer fields are excluded from the
register-pattern comparison.

QEMU TCG in this environment exercises XSAVEOPT, XSAVE, FXSAVE, AVX/AVX2, and
FSGSBASE/MSR switching. It masks AVX-512 even for a Skylake-Server model; the host
also lacks AVX-512 and /dev/kvm. AVX-512 selection/layout tests pass, but live
ZMM/opmask preservation remains to be verified on a capable emulator or machine.

Architectural references: [Intel SDM](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html),
[AMD64 system programming manual](https://docs.amd.com/v/u/en-US/24593_3.44_APM_Vol2),
and [Intel FSGSBASE guidance](https://www.intel.com/content/www/us/en/developer/articles/technical/software-security-guidance/best-practices/guidance-enabling-fsgsbase.html).

### Stages 4–5: waits, workers, and SMP scheduling

Each CPU has an independently locked FIFO run queue and idle context. The
scheduler tracks running-plus-queued load, chooses a lightly loaded allowed CPU
for publication, and lets idle CPUs steal eligible queued threads. A steal holds
only one run-queue lock; it releases that lock before acquiring the thread lock
and revalidating affinity. IRQ-safe lock order is wait queue -> thread -> run
queue. No lock crosses a context switch. IDs and slot allocation have short
separate locks, released before allocation or TLB work.

A yielding or blocking thread remains `on_cpu` until its old idle continuation
has saved its context and switched stacks. Only that continuation can publish
it as runnable. A remote wake before the switch records `wake_pending`; after
the switch it enqueues the thread normally. This prevents simultaneous execution
of one stack and closes the wake-before-park race. Queue membership checks remain
under `SCHED_DEBUG`; active-stack publication is always rejected.

`create()` without a CPU allows all currently online CPUs; an explicit CPU means
singleton affinity. `set_affinity()` accepts a nonempty online CPU mask and
requests asynchronous scheduling. Running stacks migrate only after switching
off their CPU. Queued work is revalidated on dequeue. A blocked waiter temporarily
stays on its timer CPU until cancellation and callback quiescence; it then honors
the new mask. Workers have permanent singleton affinity. CPU hotplug is absent.
Reschedule vector 0xe1 uses an atomic coalescing flag per CPU and does not wait
for an acknowledgment. The synchronous control mailbox remains independent.

`WaitQueue::wait` checks a caller predicate while holding the wait lock. Conditions
must be published before `wake_one`/`wake_all`; predicates must be bounded and
nonblocking. Wakeups recheck the predicate and cannot be assumed to transfer a
resource. Wait queues and their contexts must outlive all waiters. Deadlines use
absolute `clock::now()` nanoseconds. Timeout and signal compete under one queue
lock, with exactly one result winning. A timed waiter cannot migrate or return
until its owner-CPU timer is cancelled and any claimed callback completes.
Untimed waiters use the same temporary migration pin for the park/resume handoff.

`Completion` is sticky and wakes all waiters; callers serialize `reset()` against
reuse. `Mutex` tracks its owning thread, sleeps under contention, supports a
deadline, and rejects recursive locking. It allows barging and has no priority
inheritance. `join()` retains its target through the wait, supports deadlines,
and waits for off-stack retirement; it does not consume the caller's reference.
`reap()` still consumes only the sole owner reference. Process slots and thread
creation/reaping are available concurrently on every CPU. All process groups
continue to share the kernel address space.

One permanent kernel thread per CPU drains deferred work in batches of 32.
Submission wakes it through an IRQ-safe wait queue. Callbacks are preemptible but
must not block, allocate, or issue synchronous RPCs: a callback waiting for work
on its own worker would deadlock. Deferred execution state follows the worker
across switches, so preempting a callback does not prohibit blocking in unrelated
threads. Bootstrap drains remain available before workers start; dispatch cannot
strand queued bootstrap work behind a tickless, CPU-bound thread.

Memory operations pin the caller and enforce process/boot context: no external
spinlocks, preemption exclusions, hard IRQs, or deferred callbacks. Internal
helpers track their own pins separately. Even callers entering with IF clear
may temporarily service IPIs while waiting; the APIs restore IF on return.
Heap-pool and frame-cache locks never span VM operations or physical allocator
calls. VM region locks are acquired in increasing domain order and released in
reverse order. Physical shard locks follow the same ordering rule and never wait
for IPIs. Query walks take their region's lock; immutable kernel/direct-map walks
need none. Allocator expansion and the firmware scratch mapping remain bootstrap
operations.

The 1-GiB managed VA window has sixteen independently locked 64-MiB arenas,
with separate reservation bitmap words and placement hints. Normal allocations
prefer the caller CPU's arena, then spill to other arenas. Large requests or
fragmented free runs can span arenas using ordered locking. Two permanently
allocated upper-level table pages let these arenas share a PD without racing
parent reclamation; each arena owns complete PT pages and can retire them
independently. Borrowed mappings have one domain per 512-GiB PML4 branch across
the 16-TiB mapping window. The low trampoline branch has its own domain.

The physical allocator has sixteen cache-line-aligned shards. Ownership stripes
in 2-MiB blocks across these shards, distributing even small machines' RAM.
Ordinary single-frame requests/refills prefer the caller CPU's shard and take
one shard lock at a time. Contiguous/aligned requests lock only the shards
covering each candidate run. Releases and mixed-frame batches lock their
participating shards in ascending order and validate the complete operation
before mutation. Free counts and search cursors belong to each shard; there is
no global allocator lock or hot shared free-count counter. Host tests use mutexes
for the same shard boundaries; kernel builds use IRQ-safe spinlocks.

Each CPU owns a bounded invalidation/retirement batch. PTE mutations record up
to 32 addresses; overflow or detached page tables selects a full CR3 flush.
Local invalidation is immediate. The writer drops all its VM region locks before publishing
a shootdown and waiting for acknowledgements, then reclaims retired frames.
Managed and device virtual extents remain reserved until that wait finishes. When the
128-frame retirement buffer fills, the operation drains it and walks the page
tables again after reacquiring the lock; no parent pointer survives this gap.
Data frames are allocated and zeroed outside VM locks in groups of 32. Missing
page-table ancestors are counted under the domain locks, prepared outside them,
and checked again after reacquisition. At most three prepared table frames are
retained by a transaction; unused frames return on completion. Permission
changes use atomic bit operations to preserve hardware accessed/dirty updates.

Shootdowns use one cache-line-aligned request per sender, with release/acquire
publication to each target CPU. The receiver invalidates and acknowledges as
its final access to that request, without taking allocator or VM locks. Senders
service incoming IPIs while waiting, including when their original IF was clear.
All online CPUs participate because threads currently share one address space.
These operations remain preemption-pinned for their entire duration; shorter VM
lock holds do not yet bound scheduling latency for very large allocations.

Per-CPU frame caches retain at most 32 frames and refill/drain in groups of 16.
Cached frames remain allocated in the physical bitmap. Both frame-cache misses
and failed raw physical requests can drain caches without RPCs, including when a
constrained request needs a particular cached frame. `pages.free_pages()` excludes
these frames; `cached_frames()` reports them separately. Their sum is a coherent
ownership check only when allocation is quiescent. Per-shard free-count reads
are also approximate during concurrent allocation; allocation decisions inspect
bitmap state under the relevant locks.

`clock::now()` clamps the per-CPU qualified clock to a common atomic monotonic
value so moving a thread cannot move its deadline clock backwards. The cost is
one shared cache line; a future common TSC epoch can eliminate that contention.
Idle still uses CLI/check/STI-HLT. Optional MWAIT/MWAITX and deep idle require
separate timer/broadcast validation and are not enabled by model name.

Boot tests cover mutex contention across scheduling, remote completion wakeups,
join/reaping and process creation on APs, concurrent heap/guarded-page allocation,
IF-clear memory callers, actual idle stealing, timeout versus signal, affinity
changes while parked, and cancellation while a preempted worker still owns a
callback. A second live-register phase forces IRQ-return migration with x87,
MMX, SSE/AVX and TLS state live (AVX-512 when detected). Smoke success is printed
only after these tests finish. Existing `SELF_TESTS`, `SCHED_DEBUG`, and
`LOG_LEVEL` controls apply without an independent scheduler logging convention.

### Debug and build controls

`KLOG(level, component, format, ...)` produces `[info] cpu=0 timer: ...` lines.
Levels are error=0, warning=1, info=2, debug=3, trace=4. `LOG_LEVEL` defaults to 2;
disabled call sites do not evaluate their arguments. Supported format tokens are
`%s`, `%c`, `%u`, `%x`, `%p`, and `%%`; numeric arguments must explicitly be
`uint64_t`, and `%p` takes `void*`. Logging allocates no memory and serializes
output with local interrupts saved. Use it in boot/process context; interrupt
handlers keep counters instead. Panic and fatal-exception output bypass locks
so an interrupted logger cannot deadlock emergency diagnostics. The banner and
final boot marker remain visible even at LOG_LEVEL=0.

`SELF_TESTS=0` disables runtime self-tests while retaining initialization checks.
`SCHED_DEBUG=0` removes spinlock CPU-owner/recursion and run-queue membership
checks (default 1). Essential lifetime and preemption safety checks stay enabled.
Diagnostics use the existing `scheduler`, `thread`, `process`, `preempt`, `lock`,
and `irq` components; no serial output is added to normal lock/switch paths.
`FORCE_FXSAVE=1` disables XSAVE and AVX state for the legacy fallback test;
`FORCE_XSAVE=1` disables only XSAVEOPT, selecting plain XSAVE when available.
`FORCE_MSR_TLS=1` disables the FSGSBASE fast path. These switches never invent
hardware support; FXSAVE takes precedence if both save overrides are specified.
Startup logs identify the selected backend, image size, XCR0 mask, and TLS path.
`SELF_TESTS=0` also omits the large SIMD test buffers and assembly probe.
`FORCE_XAPIC=1`, `FORCE_REFERENCE_CLOCK=1`, and `FORCE_COUNTDOWN=1` disable optional
backends without inventing unsupported capabilities. A firmware-enabled x2APIC
cannot be downgraded by the override. Flags are tracked in the build directory,
so changing them rebuilds affected kernel objects without requiring `make clean`.
Use separate `BUILD_DIR`s to retain multiple configurations. The linker rejects
global constructors; initialization must be explicit, including placement
construction of thread objects. Normal fault-report formats remain stable for
the deliberate-exception tests.

### Responsibilities and hardware policy

Keep five components separate: firmware discovery, controller programming,
logical interrupt dispatch, time measurement, and deadline delivery. Device
handlers must not know whether the local APIC uses MMIO or MSRs, and software
timers must not know which hardware comparator delivers their next wakeup.

| Responsibility | Preferred implementation | Fallback/policy |
| --- | --- | --- |
| Local interrupt controller | x2APIC when enumerated and usable | xAPIC with uncached MMIO |
| Device interrupts | MSI-X when PCI/device support exists, then MSI | I/O APIC for platform/legacy lines and routed INTx |
| Clock reads | Validated invariant TSC | HPET, then ACPI PM timer |
| Per-CPU deadline interrupt | TSC-deadline when enumerated and time conversion is trustworthy | Calibrated local-APIC one-shot countdown |
| Reference/calibration timer | HPET main counter | ACPI PM timer; optional bounded PIT channel-2 calibration |
| Broadcast wakeup | HPET comparator when required by idle policy | Restrict idle states until a reliable wakeup source exists |

Feature detection, not the Skylake/Zen1 family label, selects these paths.
Both local-APIC backends are first-class: xAPIC is required for the Zen 1
target, while Skylake can use x2APIC. Keep dispatch, EOI ownership, affinity,
IPIs, and timer queues independent of the register-access backend, and test
both paths explicitly.
Require neither x2APIC nor TSC-deadline for the baseline. Keep the PIC masked;
do not build a second general interrupt subsystem around it. Reserve/remap its
legacy vectors so any residual legacy delivery cannot collide with exceptions.
Record vendor/model/stepping and microcode revision for applicable documented
errata. Provide boot overrides to force supported APIC/clock backends or disable
an optimization; overrides must never invent a capability the CPU lacks.

The APIC backend follows the
[Intel system-programming manual](https://cdrdv2-public.intel.com/835754/253668-sdm-vol-3a.pdf).
HPET enumeration and comparator capabilities follow the
[HPET specification](https://www.intel.com/content/dam/www/public/us/en/documents/technical-specifications/software-developers-hpet-spec-1-0a.pdf).
The backend must use the appropriate Intel/AMD ordering requirements rather
than assume that volatile C++ accesses serialize MMIO/MSR operations.

### Discovery before enabling interrupts

Extend the validated Multiboot2 view to expose ACPI RSDP tags (prefer the newer
revision, accept the older one). Follow XSDT/RSDT with strict length, checksum,
address-overflow, and record-boundary checks. Copy compact normalized metadata
instead of leaving dispatch dependent on raw firmware structures. A minimal
static-table parser suffices for this milestone; no AML interpreter is needed
for local APIC, I/O APIC topology, or basic HPET operation.

Read MADT local-APIC/x2APIC processor entries, I/O APICs and their GSI bases,
interrupt-source overrides, local-APIC address override, and NMI connections.
Read FADT for PM timer access and platform flags, and HPET for the timer block.
Cross-check I/O APIC pin counts by reading controller capabilities. Reject
conflicting GSI ranges, impossible record lengths, and contradictory routes.
Maintain separate types for CpuId, ApicId (32 bits), Gsi, IrqId, and Vector;
none are interchangeable or assumed dense.

The [ACPI table definitions](https://uefi.org/specs/ACPI/6.5/05_ACPI_Software_Programming_Model.html)
are authoritative for these routes. ISA IRQ numbers do not directly identify
I/O APIC pins. PCI INTx additionally needs firmware routing such as `_PRT` and
link devices; MADT alone is insufficient. Defer general PCI INTx/SCI enablement
until the corresponding PCI/ACPI driver owns those sources.

A small firmware mapping/copy helper is a prerequisite. The direct map excludes
ACPI reclaim/NVS/reserved ranges, and the current MMIO API is not a general
read-only firmware mapping API. Reuse an existing RAM mapping when present;
otherwise map only the bounded firmware range with a consistent cache policy,
copy/validate it, and unmap the temporary view. Separately reserve virtual MMIO
ranges for controllers so drivers never pick colliding fixed addresses.

### Logical IRQs, vectors, and controller ownership

Use an IrqDescriptor containing source identity, routing/affinity, trigger and
polarity, controller operations, installed actions, and lifecycle state. Each
CPU has a 256-entry vector-to-descriptor table and a vector allocation bitmap.
The same vector number can serve different sources on different CPUs. Keep a
small controller operation table and explicit flow functions; a large generic
controller-class hierarchy is unnecessary for this one-architecture kernel.

Proposed vector reservations: 0x00..0x1f exceptions, 0x20..0x2f legacy quarantine,
0x30..0xdf allocatable device vectors, 0xe0..0xfe local timers/IPIs/APIC error
and diagnostics, and 0xff local-APIC spurious. Allocate across APIC priority
classes deliberately. Initially do not nest maskable hard interrupts or use CR8
as a substitute for bounded handlers. The existing 0xf0 probe must be explicitly
reserved or moved into test builds.

The common path is vector lookup, source-specific flow handling, a short device
callback, and controller completion. Change the current callback contract:
**the IRQ core owns APIC EOI; the driver owns clearing/draining its device.**
Exceptions and true APIC spurious delivery do not receive EOI. Track unexpected
hardware deliveries separately from fatal CPU exceptions, with bounded logging
and source masking when the source is identifiable.

For a level-triggered line, service/deassert the device before EOI; if work must
be deferred, mask the source before EOI and unmask only after the device is
quiescent. Keep APIC EOI broadcast enabled initially so I/O APIC remote-IRR state
is cleared. Edge/MSI sources require their own device-drain/rearm rules, not the
same automatic masking sequence. Support action chains only for truly shared
lines, with handled/not-mine results and storm detection.

Initialize routes masked. Publish the descriptor and target vector before
programming/unmasking hardware. I/O APIC selector/window accesses share a
controller lock; redirection updates keep the source masked while destination
and mode fields change. Start with explicit physical destinations and stable
affinity, then place MSI-X queues near their consumer CPUs.
Inspect IA32_APIC_BASE and firmware topology before selecting a backend; handle
firmware that already enabled x2APIC without an unsafe mode downgrade. Initialize
only implemented LVT entries, leave unowned inputs masked, and apply MADT NMI
settings after their entry paths are ready.

Unregister and migration use a lifecycle: quiesce/mask the producer, synchronize
handlers and pending delivery on old target CPUs, change routing, and retire
old vectors only after they are safe to reuse. Synchronizing current callbacks
alone does not drain a pending APIC request. Keep a quiescing descriptor alive
for late delivery; do not immediately hand its vector to another device.

x2APIC's wider CPU IDs do not widen conventional I/O APIC/MSI destinations.
Before interrupt remapping exists, constrain device affinity to representable
APIC IDs and reject unsupported requests without truncation. Later VT-d/AMD
interrupt-remapping support can expand routing without changing driver IRQ IDs.

### Per-CPU state and execution contexts

Move GDT/TSS/IST storage, vector bindings, IRQ depth/current context, pending
work, statistics, timer state, and APIC identity into CpuLocal. Instantiate the
BSP first and initialize identical structures for APs later. The immutable IDT
and assembly stubs can be shared. GS-based kernel per-CPU access is suitable;
user SWAPGS entry/return and its NMI corner cases must be audited before ring 3.

Keep hard IRQ callbacks bounded: no sleeping, general heap allocation, polling
serial output, or unbounded device draining. Queue preallocated/intrusive deferred
work with duplicate suppression and defined full-queue behavior. Before a
scheduler exists, the normal boot/idle loop executes deferred work with IF set;
a worker thread can later take over the same queue. Never run arbitrary timer
callbacks while holding a timer lock or from the assembly entry path.

Use irq_save/irq_restore helpers that restore the previous IF state. Interrupt-
shared spinlocks disable local IRQs before acquisition; they also provide SMP
exclusion once APs exist. Current PMM/VMM/heap calls must remain in explicitly
protected process context, with no allocation in hard IRQs. Add subsystem locks
before allowing concurrent allocation on multiple CPUs. MMIO and published IPI
mailboxes need the backend's hardware ordering barriers as well as compiler/
release-acquire ordering.

Keep NMI, double fault, and machine check out of ordinary locks and work queues.
Use bounded emergency diagnostics/per-CPU records. If recoverable NMI handling
is added, account for IST re-entry; fixed IST tops are not general nested IRQ
stacks. A separate per-CPU regular IRQ stack can be added using an outermost-
entry software switch if stack-depth measurements justify it.

### Clock sources and clock events

Expose `monotonic_now_ns()` independently of `clock_event.arm(deadline_ns)` and
`clock_event.disarm()`. Wall time from RTC/calendar services is a separate layer;
changing wall time must never move a monotonic timer deadline.

Qualify invariant TSC, supported ordered-read instructions, frequency knowledge,
and cross-CPU consistency separately. Prefer usable CPUID clock-ratio/crystal
information; if incomplete, calibrate against HPET or PM timer using several
bounded samples and reject outliers. Do not substitute CPU turbo/nominal MHz.
Invariant frequency alone is not proof of synchronized CPUs or VM stability.
Check offsets when each AP comes online, and retain a reference-clock fallback.
Choose an architecturally correct ordered TSC-read helper for the CPU; avoid
assuming bare RDTSC or one LFENCE recipe is adequate everywhere.

Convert cycles using checked integer arithmetic and precomputed scale/shift;
keep division and calibration out of IRQ paths. Readers should use a stable
conversion snapshot without a global lock/cache-line write on every timestamp.
If a sequence counter protects rare updates, its writer cannot be preempted by
an IRQ reader; NMI diagnostics need raw cycles or a separate non-spinning path.
Suspend/resume and a changed clock source require an explicit new epoch while
preserving monotonic continuity.

Prefer TSC-deadline events when usable; otherwise calibrate local APIC countdown
frequency independently and use one-shot mode. Handle already-expired deadlines,
minimum/maximum representable delays, long-delay rearming, cancellation, and
interrupts already pending when a deadline changes. In xAPIC mode, order timer
LVT MMIO setup before the TSC-deadline MSR write. APIC backend selection happens
at initialization, not via CPUID checks in each interrupt.

HPET should normally supply calibration/reference reads, not every fast clock
read or a global periodic scheduling tick. Validate its reported period and
counter width, keep legacy replacement off, and select comparator routes from
capabilities rather than assuming a GSI. When using a comparator, enforce a
safe programming margin, recheck time after programming, and clear level status
before controller EOI. Account for wrapping HPET/PM counters and schedule
maintenance before their extension becomes ambiguous. If neither TSC nor the
local timer is trustworthy, use a validated HPET/PM clock with a working HPET
clock event or report that no reliable timer configuration exists.

Detect always-running local timer behavior separately from TSC invariance.
Initially use ordinary HLT and avoid deeper idle states without a guaranteed
wakeup source. Later, one HPET comparator can wake a designated CPU which sends
IPIs to CPUs with stopped local timers. This broadcast service is only for CPUs
that need it; normal deadlines stay local.

### Software timers and SMP scaling

Maintain a min-heap per CPU. Timer nodes carry an absolute monotonic deadline,
heap index, state/generation, and callback/context; insertion/removal is O(log n).
Reprogram hardware only when the earliest deadline changes. The timer ISR reads
time, removes a bounded batch of expired nodes, queues their callbacks, programs
the next event, and completes the IRQ. If due work remains, arrange a bounded
prompt follow-up. Disarm when idle and no maintenance event is required.

Periodic timers advance from their previous deadline to avoid drift, with a
specified skip/coalesce policy after delays. Cancellation distinguishes queued,
running, and completed callbacks; synchronous cancellation is process-context
only and cannot wait on itself. A scheduler quantum later becomes another local
deadline, not a reason to require a permanent global tick.

Remote insertion uses a small per-CPU mailbox and a coalesced reprogram IPI when
needed. Publish work before sending the IPI and close the drain/clear race so a
new request cannot be lost. Start with simple irq-safe locking; introduce a
lock-free queue only if measurements justify it. Reserve IPIs for reschedule,
timer reprogram, TLB shootdown, cross-CPU calls, and stop/debug. CPU offlining
must move timers and IRQ affinities before disabling local delivery.

### Implementation sequence and acceptance tests

1. **Discovery and interrupt-safe primitives.** Add CPUID capability records,
   ACPI table parsing, firmware/MMIO mapping ownership, CpuLocal for the BSP,
   irq_save/restore, and bounded deferred work. Host tests cover malformed
   tables, overrides, sparse IDs, and conflicting routes.
2. **Local APIC and real delivery.** Implement xAPIC/x2APIC backend selection,
   masked LVT initialization, NMI configuration, spurious/error handling, central
   EOI, and self-IPI tests. Enable IF only after all entry state is valid; use a
   race-free check-work/sti-hlt idle sequence.
3. **Clocks and one-shot timers.** Bring up HPET/PM references, validate/calibrate
   TSC and countdown timing, select clock source/event, and test arm, disarm,
   cancellation, early/late delivery, and monotonic conversion with fake clocks
   plus actual timer interrupts. Log the selected backend and frequency.
4. **External IRQ routing.** Add I/O APIC routing and source lifecycle; route a
   controlled HPET comparator or other owned device to prove real device-to-CPU
   delivery, clearing, EOI, masking, and rearm. Add MSI/MSI-X when PCI enumeration
   and a suitable driver exist; do not claim this works based on software INT.
5. **SMP.** Add a reserved low AP trampoline (the old identity map is gone), AP
   startup/handshake, per-CPU state, IPI ordering, timer queues, and interrupt
   migration. Validate high/sparse APIC IDs, concurrent cancellation, vector
   lifetime, affinity changes, and TLB-shootdown acknowledgment.

QEMU TCG covers baseline xAPIC/countdown/HPET paths and negative feature tests.
Use KVM or hardware for optimized paths that TCG does not implement; verify the
selected backend rather than trust a CPU model name. Test HPET absent, deadline
absent, x2APIC absent, reference-counter wrap, stalled calibration, spurious
interrupts, level-triggered retrigger/storms, and multiple CPUs. Track interrupts
per CPU/source, maximum hard-IRQ duration, timer lateness, deferred-queue high
watermarks, and stray/spurious counts. Extend existing memory and IST tests so
these changes cannot silently regress the current foundation.

## Kernel memory management

Kernel physical allocation, virtual mappings, guarded page allocations, and a
heap are implemented. The interfaces live in `memory.hpp`, `virtual_memory.hpp`,
and `heap.hpp` under `kernel/include/kernel/`. All allocation/mutation interfaces
support concurrent process/boot callers on all CPUs, preserving IF. IRQ/deferred
contexts and caller-held spinlocks/preemption exclusions are rejected. Memory
lock acquisition may temporarily enable interrupts to service TLB IPIs; see the
stages 4–5 contract above. Acknowledged remote invalidation precedes reclamation.

### Layout and initialization

| Virtual range | Purpose |
| --- | --- |
| `0xffffffff80000000 + physical` | Linked kernel text, rodata, data, BSS, and stacks |
| `0xffff800000000000` through `0xffffbfffffffffff` | Physical direct-map window, up to 64 TiB |
| `0xffffc00000000000` through `0xffffcfffffffffff` | Caller-managed borrowed mappings, including MMIO |
| First 1 GiB at `0xffffd00000000000` | Owned page allocations, heap, and dynamic guarded stacks |
| Low `0xb8000` page only | Uncached VGA console compatibility mapping |

The 1 GiB owned-allocation arena is a virtual-space policy, not a physical RAM
limit. Its size is `allocation_pages` in `virtual_memory.hpp`. Page zero and all
other low addresses, including the old kernel identity aliases, are unmapped.
Kernel text is RX, rodata is R/NX, and writable data is RW/NX. Direct-map aliases
of text and rodata are R/NX; stack guards are absent from both maps. Thus no
writable alias bypasses kernel W^X. The direct map covers complete pages of
firmware type-1 RAM, with reserved overlaps taking precedence. The retained boot
information block is explicitly mapped as well. Device ranges and firmware
holes are not mapped as RAM.

Bootstrap allocation initially uses two static bitmaps covering the first GiB.
New tables are constructed using those accessible low frames. After CR3 changes,
the boot-information view is rebased into the direct map. The kernel allocates
new bitmap storage sized to the highest RAM address and preserves every live
bootstrap allocation while expanding the allocator. Large RAM holes therefore
cost bitmap space but are never allocated. Metadata costs one bit for
eligibility and one for usage per physical page: 64 KiB per GiB of address span.
The new metadata must fit in a contiguous run of bootstrap-accessible RAM;
otherwise initialization fails explicitly. RAM beyond the CPU's physical width
or the 64 TiB layout is rejected, rather than silently truncated.

Boot data, modules, the whole loaded kernel (including bootstrap code/tables),
and allocator metadata remain owned/reserved. The small bootstrap region is not
reclaimed yet. This avoids hidden dependencies on loader or early-stack memory.
No boot module is treated as free merely because firmware labels its RAM usable.

### Physical frames and virtual mappings

`PageAllocator::allocate(count, alignment, minimum, maximum)` returns contiguous
4 KiB frames, with alignment measured in pages and optional physical bounds.
Zero means failure. Callers own the frames and must release them only after all
borrowed mappings are gone. Raw frames are not automatically zeroed. Release
validates the entire supplied run before changing its bitmap, rejecting
unaligned addresses, reserved/unallocated frames, and double frees.

`map_page`, `query`, `protect_page`, and `unmap_page` operate on explicit
`PhysicalAddress`/`VirtualAddress` values. Mutation is confined to the borrowed
mapping window; it cannot change the kernel, direct map, or owned heap mappings.
Map operations reject occupied addresses and roll back new intermediate tables
on failure. Unmap prunes empty tables. Leaf changes use INVLPG; removing a table
flushes CR3 before its physical frame is recycled. The frame backing a borrowed
mapping remains the caller's responsibility.

Dynamic mappings are data-only (R/NX or RW/NX). Executable mappings and permission
transitions for a future program loader need an explicit alias/ownership policy
before exposing such an API. Fixed large direct-map leaves are immutable;
dynamic mappings use 4 KiB leaves, so there is no runtime large-page splitting
or promotion in this implementation.

`physical_pointer` returns a direct-map pointer, or null for an unmapped range.
`map_mmio` maps a page-aligned device range uncached without touching the device;
on failure it removes only mappings created by that call. An uncached mapping
of already direct-mapped RAM is rejected to prevent conflicting cache aliases.
The CPU must support PAT, with entry 0 set to WB and entry 3 to UC. Initialization
checks this firmware state and fails if it differs; it does not reprogram live
cache types. UC uses PCD+PWT, with the PAT bit clear. Write-combining mappings are
not exposed yet.

`allocate_pages(count, guard)` owns zeroed physical frames and a contiguous
virtual range; physical backing need not be contiguous. With `guard=true`, an
unmapped page precedes the returned base, suitable for a downward-growing stack.
`free_pages` takes the returned `PageAllocation`, checks the whole extent and
its guard policy, unmaps it, and returns both backing frames and empty page
tables. Partial/wrong-size frees fail without modifying the allocation. OOM at
any stage unwinds physical and virtual reservations. Metadata uses software PTE
bits for extent boundaries and ownership, plus a virtual reservation bitmap.

### Heap

`allocate(bytes, alignment)` uses slab size classes from 16 through 2048 bytes;
larger or page-aligned objects get dedicated page-backed allocations. Alignment
must be a power of two up to 4096. Each CPU has a separately locked pool, with
non-full slab lists for local allocation. Each pool retains at most one empty
slab per size class (eight pages per CPU); excess empty slabs and freed large
allocations return backing pages. `trim_heap()` explicitly releases retained
empty slabs and heap backing-allocation failure trims before retrying. Raw VM
allocation does not automatically trim heap pools. Pool locks cover metadata
only; backing allocation and reclamation happen outside them. `allocate_zeroed(count, bytes, alignment)` checks
multiplication overflow and also zeros reused slab slots. Zero-sized, invalid,
overflowing, and exhausted requests return null.

`deallocate` accepts exact live pointers, treats null as success, and rejects
interior/unknown pointers and immediate double frees. It searches owned metadata
rather than dereferencing an arbitrary supplied pointer. A 256-bucket sharded
hash index maps the pointer's page to embedded slab/large-allocation metadata.
A free copies the owner ID while holding the bucket lock, drops it, acquires that
pool's lock, and revalidates the index entry. No metadata pointer survives the
initial unlocked gap. Publication/removal always takes pool then bucket; removal
precedes backing-page reclamation. This avoids scanning CPU pools or all owned
slabs, while preserving arbitrary-pointer rejection. Hash collisions use chains;
lookup is expected constant time, not a worst-case constant-time guarantee. As with ordinary C
allocators, a stale pointer cannot be distinguished from a later allocation at
the same address. The allocator has no exceptions, global constructors, libc
calls, or dependency on global `new`/`delete`.

### CPU features and validation

NX and CR0.WP enforce kernel protections. CPUID supplies the physical-address
width and optional 1 GiB-page support. Direct-map regions use 1 GiB pages when
supported and suitable, then 2 MiB pages, and finally 4 KiB pages at boundaries,
holes, or differing permissions. No PGE/global mappings or PCIDs are enabled.
PCID/INVPCID belong with process address-space switching and safe PCID reuse;
SMEP/SMAP belong with userspace and audited user-copy helpers. Four-level paging
is sufficient for the current layout. Paging/cache/TLB rules follow the
[Intel system programming manuals](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html).

`make test` runs parser/physical allocator tests under UBSan and randomized heap
tests under AddressSanitizer/UBSan. They cover malformed maps, reservation
precedence, bitmap growth across a sparse 4 GiB boundary, contiguous allocation,
alignment, overflow, exhaustion, reuse, zeroing, invalid frees, and backing-page
reclamation. LeakSanitizer needs an environment without ptrace tracing.

`make smoke` exercises real CR3 switching, direct-map protection, borrowed
mapping/protection/remapping, MMIO mapping rollback without device access,
zeroed guarded allocations, wrong-size-free rejection, heap reclamation, and
injected OOM at each frame/table acquisition in a small page allocation. Machines
with high RAM also write/read a frame beyond the old limit, then build page
tables and heap backing in high RAM. `make test-faults` checks actual null, RX
write, NX execution, guard, direct-alias write, freed-mapping, and live
protect-to-read-only faults. `make test-interrupts` checks the descriptor/IST
foundation after the address-space change.

Useful configurations: `make smoke QEMU_MEMORY=16M`,
`make smoke QEMU_MEMORY=5G QEMU_CPU=max`, and
`make smoke QEMU_MEMORY=5G QEMU_CPU=max,pdpe1gb=off`.

Scaling boot tests exercise simultaneous shootdown senders with IF initially
clear, cross-CPU heap frees, cache drains racing refills, constrained physical
allocation under cache retention, and partial-allocation rollback. Tests also
exercise independent arenas, shared and independent borrowed-map ancestors,
permission updates, remote heap frees racing trimming, and OOM on both sides
of PT/arena boundaries. In QEMU a
257-page allocation/free cycle takes 12–13 shootdown transactions; warmed small
heap allocations take none. These are transaction counts, not hardware throughput
measurements. Host tests cover atomic batch-release validation, warmed heap
reuse, pressure trimming, and randomized allocation under ASan/UBSan. Eight host
threads concurrently exercise physical shards, constrained requests, cross-shard
contiguous runs, and batch ownership without duplicate live frames.

### Remaining process/SMP work

The kernel memory layer supports the existing SMP scheduler and device mappings. Future process
support still needs separate address spaces, user-region/backing-object
metadata, executable-loader policy, demand paging, copy-on-write, and recoverable
user faults. Concurrent kernel allocation and acknowledged SMP TLB shootdowns
are implemented; separate address spaces will need active-CPU tracking and
address-space-specific invalidation, with CPUID-gated PCID/INVPCID support.
The kernel scaling work includes VM region/arena locks, striped physical
allocator locks, indexed heap ownership, and preparation outside VM locks.
NUMA placement, adaptive hash sizing, smaller VM lock domains where contention
justifies them, and preemptible bulk-memory transactions remain possible
extensions.
Buddy allocation, page-size promotion, and boot-memory reclamation remain future
work.

## Raw disk layout

All sectors are 512 bytes. There is no partition table or filesystem.

| Location | Contents |
| --- | --- |
| LBA 0 | GRUB BIOS `boot.img`, patched to find the core at LBA 1 |
| LBA 1 onward | GRUB `core.img`, with biosdisk and multiboot2 modules |
| LBA 2048 onward | Kernel ELF bytes, padded implicitly to whole sectors |
| After kernel | Unused zero-filled space for later disk-layout work |

The builder embeds `multiboot2 (hd0)2048+COUNT` followed by `boot` in GRUB's core.
The kernel stays an ELF image so GRUB can load its segments and zero its BSS;
it is stored directly on disk without a file container. `grub-mkimage` generates
the core; the builder patches the BIOS boot-sector pointer and diskboot blocklist
using GRUB's i386-pc format. No mount, loop device, root privilege, or installation
to a host disk is needed. The image builder reports the first unused sector.

The blocklist assumes QEMU exposes the image as the first BIOS disk, as the Make
targets do. Moving the kernel requires regenerating the image. The unused space
has no root filesystem yet; adding one will require a disk layout and driver.

References: [GRUB blocklist syntax](https://www.gnu.org/software/grub/manual/grub/html_node/Block-list-syntax.html),
[Multiboot2 specification](https://www.gnu.org/software/grub/manual/multiboot2/multiboot.html),
and GRUB's [BIOS boot offsets](https://github.com/rhboot/grub2/blob/master/include/grub/i386/pc/boot.h),
[core offsets](https://github.com/rhboot/grub2/blob/master/include/grub/offsets.h),
and [installer implementation](https://github.com/rhboot/grub2/blob/master/util/setup.c).
