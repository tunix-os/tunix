# Kernel design

## Project priorities

Tunix targets standard desktop systems with fast consumer-grade x86 hardware:
for example, a Ryzen 9950X, PCIe Gen 5 SSD and 64 GiB of DDR5-6000 RAM. It aims
for scalability, performance, practical security and deliberate use of modern
CPU extensions. It is not a mission-critical or maximum-assurance OS.

Discover platform topology and assigned resources at boot. PCI IDs may select
device implementations; motherboard measurements belong in replay fixtures.
A hardware fixup needs an observed departure from the normal protocol, a
narrow match and an explanation in the responsible subsystem. See the
[hardware discovery](hardware-discovery.md) for the handoff sequence and coverage.

Scale capacity with available resources and workload demand. Prefer per-owner
allocation and accounted growth for queues and registries. Give each hard limit
a concrete reason (hardware geometry, wire format, or an explicit resource
budget), document exhaustion behavior and test above ordinary defaults. Bound
work per turn separately so fairness continues to hold as capacity grows.

Representative desktop and development guests start at 8 GiB of RAM. Smaller
guests exercise deliberate cache pressure, compression and low-memory recovery.

Its monolithic/microkernel/exokernel hybrid is an architectural experiment:
can IOMMU-backed device isolation, shared-memory IPC and qualified WAITPKG/MWAITX
waits bring userspace service performance closer to monolithic designs?
UINTR and FRED are potential future experiments, not implemented performance
claims. VFS, filesystems, page cache, block drivers and other syscall-heavy,
performance-critical machinery deliberately remain in kernelspace.

Service isolation and fine-grained capabilities/permissions are design goals,
with their overhead minimized and measured. Use efficient setup/authorization
and lifetime management to support fast steady-state paths. A smaller trusted
computing base or stronger failure guarantee is not automatically worth an
extra service boundary, copy, syscall, flush or global serialization point.

Memory safety, coherent live state, permission enforcement and truthful API/error
behavior remain essential correctness requirements. Stronger crash persistence,
extra hardening and conservative resource policies are tradeoffs: justify their
cost against the desktop use case instead of silently prioritizing them above
performance. Existing subsystem contracts describe current behavior; they are
not an instruction to preserve every conservative policy indefinitely.

For storage, Linux is the performance and ordinary-semantics reference. The
implemented policy is buffered data/metadata writeback with persistence at
explicit synchronization boundaries. Ext2 uses canonical inode pages, persistent
read/write windows and per-inode synchronization dependencies, with whole-mount
closure when ownership is unknown or exceeds the bounded ledger. Unjournaled
ext2 may lose unsynchronized changes or need fsck after a crash. FAT32 retains
synchronous structural edits. Preserve fsync, synchronous-write and clean-shutdown
semantics; see [filesystem synchronization](filesystem-sync.md) and the
[current measurements](storage-benchmark.md#follow-up-stage-5-qualification-and-peer-refresh).

## Current architecture

The kernel is mostly monolithic, with separate process, memory, interrupt,
firmware, driver, and IPC boundaries. Static init/libc, private user address
spaces, COW fork/clone/exec/exit/wait, basic signals and driver-thread IRQ delivery
are implemented. A kernel VFS with an embedded root/devfs and a kernel PS/2
driver, signed userspace terminal service and a native BusyBox command suite are implemented. Writable FAT32/ext2 are available through explicit kernel mounts, with native
ext2 ownership/ACLs and an opt-in disk root. `make run` launches BusyBox sh; `BASH=1` selects optional Bash and `BUSYBOX=0` selects keytest. Channels,
pipes, socket pairs, scoped services, shared backing/rings
and the POSIX/SysV IPC subsets are described in [the IPC contract](ipc.md). [VFS and keyboard design](vfs.md) records backend
boundaries and the current file/terminal subset.
[USB input](usb.md) keeps controller DMA and transfer retirement in the kernel,
with HID/layout/repeat in an authenticated userspace service and a private shared
link to the terminal. Applications retain ordinary terminal descriptors.
[Userspace design](userspace.md) records the ABI, invariants and POSIX subset. The default scheduler
is CPU-local EEVDF; `SCHED_POLICY=fifo` retains the original comparison policy.
Cold private and ordinary POSIX/SysV shared pages use a default-on
[VM-integrated compressed backing tier](vm-pages.md), coordinated with clean
file/image eviction. Resident transport/DMA/CET backing remains excluded;
runtime controls bound pool and worker costs. There is no disk swap yet.
Immutable CPUID core/LLC groups are discovered at boot, with singleton fallback for unknown
topology; placement now prefers idle physical cores and applies bounded LLC affinity.
Native [thread affinity](thread-affinity.md) permits same-process placement within
an immutable process CPU ceiling. Ordinary services and drivers leave placement
to the scheduler rather than assigning one core per service; logical queue/socket
owners are worker identities that survive CPU migration. Fixed placement is an
explicit benchmarking condition. NUMA placement and SMT capacity weighting remain deferred. Performance-only scheduler diagnostics and
controlled benchmarks are described in [the comparison report](scheduler-comparison.md).

An opt-in [kernel block layer](storage.md) with AHCI and [NVMe](nvme.md) backends now supports isolated virtual
data disks, asynchronous reads/writes and cache flush. Owning VFS paths and
[bounded namespace/cache foundations](vfs-foundations.md) are implemented,
including kernel link/unlink/rename and reserved writeback resources. Disk
partition discovery and read-only MBR/GPT views with enforced media write exclusion
are implemented. [FAT32](fat32.md) provides long names and fragmented files;
[ext2](ext2.md) provides native ownership/modes, access ACLs, hard links
and confined symlinks. Both support writable mounts. Normal `make run` retains
the embedded root; `make demo` selects ext2. [Disk executable snapshots](disk-exec.md) support
static/dynamic programs with stable main/interpreter/DSO bytes. Public mutation syscalls, native ACL updates and privileged exec are implemented;
see [writable filesystems](writable-filesystems.md).

[Service-backed libc dispatch](service-dispatch.md) shares bounded binding
lifetime, checked copies and explicit completion outcomes between terminal I/O
Internet sockets and a scoped echo-stream qualification service. Real descriptors and native
syscall semantics remain authoritative. The accompanying
[authority audit](service-authority-audit.md) records consolidation and limits.

The subsystem split is recorded in [the hybrid architecture](userspace-kernelspace-split.md).
The initial service authority uses compiled kernel role policy, with
build-signed executable identity and controlled launch. A userspace policy daemon
and manager hierarchy are deferred. The kernel verifies Ed25519/SHA-512 identity records for immutable embedded
init, EDU, NIC, terminal, input, compatibility, stream-srv and network-srv images before
userspace starts; compiled role ceilings are also validated before startup.
Controlled launch binds service instances to process/image lifetimes and enforces
retained-instance and device-resource limits. Ordinary exec/fork acquires no role.
The controlled EDU hardware entry receives an operating handle and private
publication scope, bound to its process/image. Resource charges survive quarantine;
physical handoff providers remain gated. See [service identity](service-identity.md).
The [device-protection plan](device-protection.md) includes implemented D1 copied
MCFG/DMAR/IVRS parsing and default-on, firmware-driven read-only PCI inventory.
Discovery publishes per-root outcomes and never assumes a Q35 host. The normal
ACPI runtime performs full initialization, retains live FACS/region mappings,
reserves firmware resources, queries `_OSC` without requesting native control,
and handles SCI/GPE/Notify events through bounded ordinary-thread workers.
Hardware initialization failure retains state and stops; it cannot be undone by
freeing the interpreter. `ACPI_RUNTIME=0` retains discovery-only AUTO diagnostics
and partial inventory, which cannot enter laboratory activation.
P1–P4 generalize management with immutable epoch/record catalog entries,
conservative isolation groups and separate reset scopes, firmware-derived
root/bridge resource trees, provider-based exclusive acquisition, and whole-unit
IOMMU takeover plans. No chipset identity/address is embedded in those mechanisms.
Normal Q35 BIOS/UEFI launches use a reviewed KVM/fw_cfg handoff profile and
boot-owned IOMMU engines with default-deny DMA, remapped keyboard/SCI, and
fault intake that retains backing. Reviewed e1000e acquisition connects these
engines to controlled signed NIC launch; default interactive targets supply one
isolated virtual NIC. Explicit laboratory adapters retain broader device tests. The normal
runtime and labs share vendor IRQ transition and Q35 handoff code.
Unknown ownership, reserved DMA requirements and incomplete discovery refuse
activation. Trusted providers supply device-specific quiescence and complete
extents. Normal launches use explicit emulator providers; the opt-in N100
diagnostic provider has also completed a controlled native activation with
restricted firmware graphics mappings (see [platform drivers](platform-drivers.md)). General
userspace MMIO/DMA/IRQ delegation is implemented for the reviewed EDU laboratory
profile. Its fixed-policy/group-admission helper has sanitizer coverage. Leases
consume acquisition/resource tokens, whole-unit requester coverage and live
bridge/ACS checks. Catalog epoch/record/policy selectors and immutable narrowed
manager views replace ordinal device selection. Each grant owns its fixed DMA
arena; STATUS, IRQ ARM and the revoke latch use short local locks. Device drain
workers run independently of fault intake, and queued hardware completions wait
outside the unit submission mutex with reserved containment capacity. BIOS/OVMF
fixtures qualify separate groups, merged-group refusal, posted-write retirement,
missing-readback quarantine and healthy-unit fault-overflow containment. Unknown
routing/firmware dependencies still reject takeover; unsupported capabilities
close their segment and group-connected units after complete routing checks.
Independent manager-process delegation and physical providers remain outstanding.
D2's controlled BAR save/size/restore now serves this acquisition protocol for
known EDU extents, alongside the separate discovery-only destructive probe fixture. A shared
ownership index prevents firmware/device
conflicts; SCI delivery pauses across remapper activation while retaining firmware
state. Physical device grants remain gated. D3 tests kernel-owned VT-d DMA isolation
under QEMU. D4 adds MSI/source validation, IOAPIC remapping and bounded fail-stop
fault containment. AMD-Vi supports ordered completion tokens and sleepable IRQ preparation;
see [AMD validation](amd-validation.md) for emulator qualification and limits.
Port-I/O EC operation regions, fixed Memory24/32 descriptors, assigned PCI INTx
links/shared kernel handlers, and opt-in reviewed virtual bridge/BAR allocation
are implemented; see [ACPI/PCI runtime](acpi-pci-runtime.md) for bounded contracts.
Translated/subtractive resource allocation, native hotplug/power management and
physical qualification remain future work.
See the current ACPI lifecycle and physical gates in the same plan. The [D0 device
contract](device-contract.md) records ownership/protocol rules with tested pure
lifecycle/bounds helpers. D5 adds opt-in laboratory EDU grants, revocable CPU
regions, dedicated DMA arenas and a confined userspace service. D6 qualifies
owner loss, late DMA, stale CPU access, quarantine, retained charges and fatal
invalidation timeout. Normal device authority is limited to the reviewed NIC launch policy.
[The service execution contract](service-execution.md) defines the implemented software
milestone and its protocol/coverage contracts. Its copied-control reference dispatcher
and fixed worker pool have guest regression coverage. The bounded copied client
retains request ownership through timeout/EINTR and classifies unresolved requests
as unknown on service loss; same-name restart requires a fresh instance and tokens.
Shared mode uses attenuated per-connection pools, private input snapshots and
worker-held mapping lifetimes. Bulk, protection, restart and retained-object quota
tests pass, including an inherited endpoint surviving its original owner. The
selectable `/bin/service-demo` exercises copied/shared mode without self-tests;
busy/sparse clients also progress alongside unrelated runnable work. Setup failure
injection checks descriptor/object rollback, including partial mappings.
[Whole-service measurements](service-benchmark.md) retain pinned copied/shared and
mixed-load baselines; deeper memory/copy attribution and longer tail studies remain.

## CPU and compilation contract

Every BSP/AP passes a generic, general-register-only CPUID gate before entering
modern compiler-generated C++. Admission is feature-based, using the common
Zen 3/Tiger Lake-class feature set: the hardware part of x86-64-v3 plus APIC, NX, PAT,
RDTSCP, FSGSBASE, CLFLUSH, ADX, AES-NI, PCLMUL, SHA-NI, SMEP, SMAP, INVPCID, PKU, and CET shadow stacks.
RDPID is also part of the intended Tiger Lake/Zen 3 minimum, but the current
`cpu_policy.hpp` admission mask does not yet enforce it. This is an implementation
gap, not a checked capability on which code can currently rely unconditionally.
PKRU storage (XCR0 component 9) is required. Kaby Lake lacks CET. OSXSAVE is configured by the kernel and is
not a hardware admission bit. CPU family names do not substitute for checks.
Older CPUs missing any required feature stop with a serial diagnostic. SMEP/SMAP
are required by admission and enabled on every CPU. Always-on KPTI uses paired
roots, with supervisor-only entry code/data/stacks in the restricted user root.

Production C++ uses `-mgeneral-regs-only`. After admission, the compiler may use
BMI1/BMI2, POPCNT, LZCNT, and ADX. `KERNEL_TUNE` controls scheduling/tuning without
changing admission; its default is `generic`. SIMD tests are isolated translation
units. `make check-gpr` checks the production objects for FP/SIMD instructions.
The build uses the kernel code model, no red zone, no host libc/libstdc++, no
exceptions/RTTI, and no global constructors. Heap allocation is explicit through
`memory::allocate`; allocating global `new`/`delete` are not provided.

| Facility | Policy |
| --- | --- |
| AVX/AVX2, optional AVX-512 | Explicit code only; CPUID and enabled XCR0 state gate use |
| Extended-state saves | Prefer XSAVEOPT; XSAVEC if XSAVEOPT is absent; otherwise XSAVE |
| FSGSBASE | Used for FS switching; diagnostic MSR fallback remains available |
| PCID/INVPCID | PCID optional, INVPCID mandatory; per-CPU kernel/user tags 0/1, invalidated before reuse |
| CLFLUSHOPT | Explicit gated helper, CLFLUSH fallback, completion fence |
| PREFETCHW | Explicit gated helper, PREFETCHT0 fallback |
| MONITOR/MWAIT or MONITORX/MWAITX | Shallow idle only, with ARAT and IF-enabled wakeups |
| x2APIC / TSC deadline | Optional independently validated controller/event backends |

Cache flush helpers require valid mapped kernel storage and do not promise
persistent-memory durability. Prefetch helpers are available for measured use;
the kernel does not indiscriminately prefetch every allocation. PCID setup is
per CPU: full roots use tag 0 and restricted roots tag 1. User tags are invalidated
before scheduler reuse; entry/exit uses no-flush only with PCID. No-PCID machines
flush on both root transitions. INVPCID also accelerates context-0 invalidation
without PCID. Multiple cached process pairs remain future work. No global PTEs are used.

## Boot and protection

BIOS loads GRUB from raw sectors; UEFI loads x86-64 GRUB from an EFI System
Partition. Both load the same ELF64 kernel using the Multiboot2 i386 handoff.
GRUB must terminate EFI boot services; a live-services tag is rejected.
No EFI entry stub or runtime-service calls are used. The bootstrap identity map
covers the 32-bit handoff address range (4 GiB); initial allocator metadata
still uses RAM below 1 GiB. Loaded kernel pages and the retained boot block
receive explicit protected direct aliases even when EFI marks them reserved.
The AP trampoline selects a usable, unoccupied page below 0x90000 rather than
assuming 0x8000 is free; its GDT and far-jump addresses are patched before SIPI.
Assembly starts in protected mode, creates temporary low/high mappings, enters
long mode, validates the CPU, and calls C++ on the high-half stack. The runtime
kernel lives at `0xffffffff80000000 + physical`; its direct RAM map starts at
`0xffff800000000000`. Temporary identity RAM mappings are discarded.

NX and CR0.WP enforce RX text, read-only/NX data, writable/NX ordinary storage,
and unmapped guards through kernel aliases. The direct map uses suitable 1 GiB
or 2 MiB leaves and 4 KiB leaves at holes and protection boundaries. Physical
address width and RAM coverage are validated. RAM above 4 GiB is supported;
physical allocator metadata initially comes from the low bootstrap window.
Console output goes to COM1 and a display selected from Multiboot2 tag 8.
BIOS raw images select VGA text; EFI uses GRUB's GOP-backed RGB framebuffer.
The parser validates pitch, dimensions, address arithmetic and disjoint RGB masks;
24/32-bit modes at least 640x400 and at most 64 MiB are supported. Indexed modes
are rejected. Framebuffer pages are excluded from allocator ownership and the
write-back direct map, and mapped supervisor-only, NX and UC at
`0xffffe00000000000` (including an unaligned physical-page offset). Full process
roots share this mapping; restricted KPTI roots do not expose it. Paging self-tests
check framebuffer attributes and absence of a conflicting direct alias.
The allocation-free renderer uses an 80x25 RAM cell buffer, an 8x16 ASCII font,
scoped foreground colors, scrolling and an underline cursor. Only changed cells
and old/new cursor cells are repainted. The initial framebuffer clear is bounded
by the validated byte size. UC rendering prioritizes correctness; write-combining
and GPU acceleration remain future work. Before permanent paging/display setup,
boot diagnostics reach serial only. EFI without a supported display fails with
a serial diagnostic; BIOS without a display tag retains the VGA fallback.
The VGA alias is supervisor-only as well.
The console's 16 foreground colors use VGA attributes and scoped ANSI SGR on
serial. Debug severity colors affect only their initial tag; bodies remain in
the normal foreground. `console::printf` and logs share an allocation-free
formatter and record lock. The lock excludes local IRQ/preemption reentry;
it must not be acquired from IRQ/NMI/fatal paths. Plain emergency writes bypass
it and may interleave. A color is a call argument, never shared mutable state,
so interrupting one write cannot change its display foreground. The smoke runner
strips SGR only for matching diagnostics and preserves color in displayed logs.

Each CPU owns a GDT, 104-byte TSS, guarded emergency stacks, GS-based local state,
interrupt dispatch table, timers, and scheduler. Shared IDT entries are DPL0
interrupt gates; INT3 is the sole DPL3 exception gate. Selectors are kernel code/data `0x08/0x10`, reserved user
code/data `0x23/0x1b`, and TSS `0x28`. IST1/2/3 handle double fault/NMI/machine
check. SYSCALL/user IRQ entry establishes trusted GS and kernel stacks.
Paranoid IST entry handles SWAPGS transition windows without trusting the sign
of arbitrary user GS. IRETQ returns and signal contexts are validated. User
faults become signals; kernel faults and real NMI/machine-check events are fatal.

## Interrupt and extended-state ownership

Assembly saves all GPRs, normalized vector/error state, and CR2 before dispatch.
The ordinary handler path does not touch FP/SIMD state. Every handler and all its
callees must obey the general-register-only contract. Handlers that explicitly
need SIMD register with `HandlerState::simd`; entry then saves the full enabled
state in a private aligned stack image, restores a clean handler environment,
and restores interrupted state before IRET. Nested explicit SIMD handlers have
separate images. Entry checks the remaining stack space before reserving each
spill. New handlers default to the general-register path.

All thread switches eagerly save/restore FP/SIMD state regardless of the IRQ
entry path. IRQ-return preemption leaves the interrupted frame on its thread
stack, switches through the idle continuation, and resumes the same epilogue.
FS and inactive user GS bases are preserved; active kernel GS remains CPU-local.
RSP0 and SYSCALL use permanent per-CPU entry stacks; frames move to the selected
thread stack after loading its full root. Kernel threads share
one CR3; user threads switch private roots and publish active-CPU membership.
User invalidation targets that membership; shared kernel changes still broadcast.

Persistent images are initialized before XSAVEOPT is used. Transient images
never use modified-state skipping. XSAVE/XSAVEOPT use the standard layout;
XSAVEC uses the compacted layout, including XCOMP_BV and CPUID-specified component
alignment. XRSTOR accepts both. The BSP selects the format, mask, and size, and
APs validate the exact common layout. Enabled state includes x87/SSE, AVX when
available, all dependent AVX-512 components when enumerated, and PKRU (component 9).
MPX, AMX, and supervisor XSAVE state are excluded. User and kernel SSPs have explicit
context-switch ownership. CET policy is
immutable per CPU, avoiding redundant policy MSR writes on switches. FXSAVE diagnostics preserve PKRU
separately at offset 512 in a 576-byte image. Thread, idle, and signal images
follow the admitted CPUID layout. The canonical reset image contains only the
legacy region and XSAVE header. XRSTOR initializes the extended components
whose state bits are clear. [Linux FPU state initialization](https://github.com/torvalds/linux/blob/v6.12/arch/x86/kernel/fpu/core.c)
`FORCE_FXSAVE`, `FORCE_XSAVE`, and `FORCE_XSAVEC` are mutually exclusive diagnostics;
forcing an unavailable backend fails explicitly. The hardware admission gate
still applies to diagnostic builds.

## CET and protection-key state

CET shadow stacks are mandatory in supervisor and user execution after bootstrap;
IBT and PKS are separate features and are not enabled. CR4.CET is set only after
CR0.WP. Each BSP/AP activates supervisor CET through a fresh, nonreturning assembly
continuation, avoiding returns through pre-CET call frames. Ordinary C++ stays
GPR-only; CALL/RET checking needs no compiler-inserted software shadow stores.

Each kernel thread owns a guarded 32-KiB shadow stack and a saved restore-token
address. Context switching uses RSTORSSP/SAVEPREVSSP, preserving suspended IRQ
frames and allowing SMP migration. Each CPU owns a 32-KiB idle shadow stack and
four 16-KiB entry/IST shadow stacks. The BSP prepares AP mappings before SIPI;
AP startup must not wait for a TLB acknowledgment from the polling BSP.

SYSCALL leaves supervisor SSP zero. After loading the full root, assembly creates
a fresh thread restore token before its first CALL. User-origin interrupts release
the hardware-acquired entry token before the same transition. Kernel interrupts
retain hardware CS/RIP/SSP frames. User return acquires the per-CPU entry token
with SETSSBSY before loading the restricted root; IRET releases it. Restricted
roots map only entry/IST shadow pages and the IST-indexed SSP table, never thread
shadow stacks. Fatal IST paths retain their emergency stack pair.

Supervisor WRSS is enabled for audited token initialization; userspace WRSS is
always disabled. Shadow backing has no writable direct-map alias. Direct-map
huge pages split under 15 physical-domain locks (one lock per hashed 1-GiB range);
split tables remain permanent, so concurrent snapshot walks need no reclamation.
Initialized private allocations are sealed before publication, and aliases become
writable again only after stack retirement. Ordinary RO/COW mappings clear dirty
when removing write permission: RO+dirty is the architectural shadow-stack type.
CET-capable CPUs do not race a hardware dirty update into an RO PTE (Intel SDM
Volume 3A, Accessed and Dirty Flags).

Retired user tasks remain counted until their shadow mappings are reclaimed.
Exec waits for sole ownership before replacing the process address space, so
retirement cannot accidentally reclaim a sibling's stack from the new image.

PKRU is per-thread state in all save backends; CR4.PKE is enabled on every CPU.
Region metadata carries a key, initially zero, and preserves it across splits,
coalescing, demand faults, protection changes and fork/COW. There are no public
key-allocation syscalls yet. Checked copies through supervisor aliases intentionally
follow VM permissions rather than PKRU; future compartment APIs must explicitly
choose and implement their copy authorization policy. PKU is not a security
boundary against arbitrary WRPKRU instructions in mutually hostile code.

Kernel shadow backing is eager. User threads reserve a guarded 8 MiB extent and
start with 64 KiB resident. CPU shadow pushes and signal delivery can grow the
chain one sealed, charged page at a time. Private fork copies the surviving
thread's resident pages. Shadow-stack COW and public coroutine APIs remain
future work.
Native setjmp/longjmp use a bounded same-thread kernel continuation restore that
also retires abandoned signal frames; see [userspace.md](userspace.md).
IPC message delivery never transfers an SSP; shared memory cannot grant executable
mappings or shadow-stack aliases.

## Firmware, IRQs, and clocks

ACPI parsing validates checksums, lengths, memory coverage, duplicate resources,
and capacity limits before publishing topology. MADT, FADT, HPET, RSDT, and XSDT
are supported. Dense CPU IDs remain distinct from sparse firmware APIC IDs.
Firmware reads use a private read-only/NX scratch mapping during bootstrap.

Legacy PIC routes and unowned I/O APIC pins are masked before IF is enabled.
Local APICs use x2APIC when available, otherwise xAPIC. The dispatcher owns EOI;
device handlers must deassert level sources. I/O APIC control remains BSP-only,
with masked routing updates, drained old destinations, and reserved late-delivery
vectors. VT-d MSI/IOAPIC remapping is implemented in the opt-in laboratory;
general physical assignment, CPU hotplug and deep idle remain deferred.

Clocks distinguish the reference clocksource from CPU-local event hardware.
HPET or ACPI PM supplies calibration and fallback. A 64-bit HPET read uses an
immutable origin without a lock or shared write. Short reference counters need
locked wrap extension and a maintenance event at most every 100 ms.

Invariant TSC is qualified by calibration stability and optional CPUID crystal
ratios; each AP checks its rate. After admission, the BSP brackets 32 remote
samples per AP and rejects inconsistent samples or round trips over 50 us.
A successful check publishes one immutable epoch and scale for every CPU.
`now()` then reads TSC without a globally contended timestamp update. CPU-local
and running-thread floors preserve monotonicity through qualification uncertainty
and migration. They are updated with IF clear, never by remote writers.
Before qualification, or after a failed check, `now()` uses the reference source.
Strict cross-CPU ordering uses `reference_now()`; invariant frequency alone is
not a proof of zero inter-CPU skew. Suspend/resume and hotplug require new epoch
validation and are not supported yet.

TSC deadline requires a locally qualified TSC and its CPUID feature; otherwise
LAPIC countdown is calibrated independently. Intrusive per-CPU AVL timer trees
arm the earliest timer, maintenance, or scheduling deadline. Their cached minimum
is constant-time; insertion/cancellation is logarithmic and allocation-free, with
no fixed population limit. Equal deadlines use object addresses as internal ties. Hard IRQs
queue at most 32 expirations; callbacks run on deferred workers. Cancellation
must finish both queue removal and callback ownership before reclamation.

Idle masks IF, checks work, arms MONITOR where eligible, rechecks work, and uses
an adjacent STI/wait boundary. Only the shallow hint is used. ARAT is required; IF is enabled by the adjacent
STI, so the optional interrupt-break flag is unnecessary. Other CPUs use STI/HLT. No deep C-state,
broadcast timer, or MWAITX timeout policy is enabled. `MONITOR_IDLE=0` forces HLT.

## Scheduler and synchronization

CPU-local EEVDF is the default, with 5-ms requests and bounded 50-us dispatch
protection. `SCHED_POLICY=fifo` retains per-CPU FIFO queues and 5-ms competing-thread
quanta for comparison. Bounded LLC assistance adds source-owned busy pushes and
idle pulls; `SCHED_LLC_ASSIST=0` retains the local baseline. Initial topology-aware
placement scans the bounded CPU array, preferring idle
physical cores and then idle SMT siblings. Optional `SCHED_GROUP_LLC=1` adds
measured process LLC hints; it is not hierarchical group scheduling. There is no
user priority, SMT capacity scaling or NUMA policy. Current CPU capacity is 32.
Thread and kernel process-owner metadata are heap allocated; process membership
uses constant-time intrusive unlinking. Default H1/FIFO admission budgets
are 4096 threads, 1024 owners and 1024 MiB of charged storage; H2 retains
128 threads/owners and 64 MiB. Counts
include reservations, live objects and retirement awaiting final references.
The public process registry is sparse and dynamically populated; kernel owners
remain a distinct ownership layer.
A bounded CPU-mask helper handles empty/full masks and TLB acknowledgment width
is compile-time checked.

The [dynamic task/process plan](task-scalability-plan.md) addresses software-task
capacity separately: dynamic objects and IDs, resource admission, queued
reclamation, timer/runtime limits and scalable H1 bookkeeping. The implementation includes
admission, dynamic kernel object lifetime, sparse identities, queued reclamation,
intrusive timers, lazy H1 debt/epoch maintenance and dynamic pthread registries.
Historical AMD qualification reached 65,536 application pthreads in a 32-GiB
guest; the N100 was not qualified for that population. The 2026-10-26 AMD return
checks did not repeat that large task-population experiment.
Admission charges cover requested object bytes and ordinary/shadow/xstate page
backing, not user mappings, heap rounding, cached slabs or page tables. They are
not RSS. User creation leaves 32 threads, eight owners and 4 MiB unavailable to
userspace, while kernel creation still obeys the total limits. Limit/identity
exhaustion propagates as EAGAIN and backing allocation failure as ENOMEM.
Short admission locks never span allocation, queue operations or reclamation;
no admission work occurs in dispatch. Successful reap/destroy frees metadata
immediately, so callers must stop accessing the object.

The [scheduler direction](scheduler-plan.md) records current scope and remaining
experiments. Topology, telemetry,
[accounting models, integer ledger and fair queue index](scheduler-model.md) are implemented;
the CPU-local EEVDF adapter documented in the model report is now the default. Its bounded
dispatch protection is controlled by `SCHED_PROTECT_NS`; zero keeps strict
instantaneous eligibility. The [comparison report](scheduler-comparison.md) describes
bounded assistance. `SCHED_POLICY=eevdf-shared` selects the experimental H2
shared-LLC adapter, with quantized affinity-capacity allocation, coherent
multi-runner charging and owner-acknowledged off-stack slot release. Its
preallocated flow workspace, shared locking and short-event costs are part of
the comparison; it does not replace H1 as the development default.
Live shared-memory truncation follows the [VM ownership and invalidation contract](shared-memory.md).

Thread state, references, saved stacks, waits, and callback lifetime are explicit.
An active stack is never queued; the old idle continuation publishes it only
after switching away. Lock order is wait queue -> thread -> run queue. No lock
crosses a switch. Timed waiters remain migration-pinned until owner-CPU timer
cleanup completes. Completions, timed mutexes, joins, and deferred workers use
these contracts. Deferred callbacks may be preempted but cannot block, allocate,
or issue synchronous RPCs. Ordinary threads may allocate and block.

Spinlocks disable preemption. IRQ-shared locks also mask local IF. NMI/IST paths
do not acquire ordinary locks. Synchronous RPCs hold no caller locks, pin their
sender, and service incoming IPIs while waiting. Memory APIs reject external
spinlocks/preemption exclusions, hard IRQs, and deferred callbacks.

## Memory concurrency and scheduling boundaries

Physical pages have 16 cache-line-aligned ownership shards, striped in 2 MiB
blocks. Per-CPU frame caches hold at most 32 frames. Heap pools retain at most
one empty slab per size class and CPU; a sharded ownership index supports remote
frees without retaining an unprotected metadata pointer. Single-page heap allocations,
including slabs, use owned frames through the permanent supervisor RAM mapping.
Growing and releasing these allocations requires no kernel PTE edit or TLB broadcast.
Multi-page heap extents retain managed contiguous VA. Pool/cache locks never
span VM work. A heap allocation keeps the originally selected owner pool even
if backing preparation migrates its thread.

The 8 TiB managed VA window has sixteen 512-GiB arenas with independent locks
and sparse augmented extent trees. One metadata frame per reservation avoids
heap recursion; it is reclaimed with its allocation.
Borrowed mappings have one domain per PML4 branch. Domain locks are ordered;
shared managed PDPT ancestors remain permanently allocated; lower tables are
allocated lazily and reclaimed. Frames and missing table
pages are prepared outside VM locks. Removal batches invalidations and frame
retirement, drops locks for acknowledged shootdowns, then reclaims storage.
All online CPUs participate because mappings are shared. VA reservations survive
preparation, scheduling, rollback, and shootdown completion.

Bulk managed allocations checkpoint between groups of 32 prepared frames;
large frees checkpoint during validation and at retirement drains. With no retained table pointers or
locks, the VM transaction detaches prepared-frame ownership from its CPU slot,
releases internal memory pins, and services pending scheduling. On resumption,
possibly on another CPU, it reattaches the transaction and reacquires domain
locks before walking again. IF-clear callers retain their exclusion and do not
migrate. Nested VM work cannot detach an outer transaction. Contiguous physical
searches and large zeroed heap results also offer safe checkpoints. This bounds
work between preparation checkpoints, not the wall-clock duration of shootdown
waits or all reservation/physical bitmap scans. Fully preemptible RPC/reclamation and
bounded reservation scans for huge extents remain further latency work.

## Tests and measurements

`make test` exercises host parsers, physical allocation, heap ownership, timers,
CPU admission, and xstate layouts with sanitizers. A capability-gated host test
executes real XSAVEC/XRSTOR. Live QEMU tests cover faults, IST/register return,
SMP waits, concurrent mapping/reclamation, forced migration during a bulk heap
allocation, SIMD/TLS preservation across fast IRQs and switches, and rejected
CPUs. Optional XSAVEC boots either exercise the backend or verify explicit
rejection when the emulator masks that feature. Self-test source files live in
`kernel/tests`; disabled tests are excluded and dead sections are discarded.

`make benchmark` defaults to host CPU/KVM and reports TSC ticks for general vs
full-state interrupt entry, simultaneous per-CPU clock reads, bulk alloc/free,
shootdown/checkpoint counts, and warmed heap allocation. TCG is used for baseline rejection; CET
execution tests require QEMU 11+ with KVM. The current
KVM validation uses direct host execution. `make test-kvm` requires an actual
common-TSC selection and runs clock monotonicity/migration/timer tests, warmed
TLB replacement tests, and idle wakeup tests; it also boots forced reference/HLT
fallbacks. `make test-kvm-monitor` opts into native monitor waits with QEMU
`-overcommit cpu-pm=on` and verifies secondary CPUs enter and return from waits
and wake for IPIs, timer deadlines, and runnable work. Wait counters exist only
in self-test builds. Both targets use `host,migratable=off` to expose invariant
TSC, which QEMU's default migratable host model masks. Serial coverage markers
are mandatory in addition to successful boot. CPU-pm disables selected KVM
instruction exits and remains an explicit opt-in for these tests.

Build the local emulator with `make qemu-build` before any VM validation;
all Makefile VM targets use that binary across BUILD_DIR variants. See
[build prerequisites](../README.md#build-and-run) for dependencies and cleanup behavior.

Past CPU/boot measurements and their feature-specific limits are consolidated
in [historical notes](historical_notes.md#cpu-boot-and-pthread-bring-up).

## Boot disk layouts

Sectors are 512 bytes. LBA 0 contains patched GRUB BIOS boot code; core.img
starts at LBA 1, and the kernel ELF starts at LBA 2048. The remaining bytes are
unused. User executable/interpreter/library ELF bytes are embedded in kernel read-only storage.
No filesystem, partition table, mount, loop device, or privileged host
installation is involved. GRUB's embedded blocklist names the kernel's sectors.
This remains the default BIOS image, `images/tunix.img`.

`make disk-uefi` separately produces `images/tunix-uefi.img`: an MBR with a
FAT32 EFI System Partition (at least 64 MiB, sized to the embedded payload in
16-MiB steps) (type 0xef) starting at LBA 2048. It contains
`EFI/BOOT/BOOTX64.EFI`, built by `grub-mkstandalone` with the kernel and GRUB
configuration embedded. Firmware/GRUB read FAT; tunix needs no disk filesystem.
OVMF runners use a private temporary variable store and the ordinary disk boot
path, never QEMU's direct kernel loader. `make test-uefi QEMU_CPUS=2` reaches
BusyBox (or Bash/keytest with `BASH=1`/`BUSYBOX=0`), while `test-keyboard-uefi` injects PS/2 keys and
checks actual screenshot pixels. Opt-in [USB input](usb.md) uses the same terminal
service through a private input-srv ring. Secure Boot and EFI runtime services
are not implemented.

`make diagnostic-uefi` selects a separate signed diagnostic init, retaining full
ACPI/PCI discovery and normal IOMMU admission while disabling tests, disk-root
startup and interactive services. It retains a standalone EFI payload as well
as the disk image for one-time GRUB deployment. See the
[physical preflight profile](diagnostic-uefi.md) for artifacts and current limits.

Architectural references: [GCC x86 options](https://gcc.gnu.org/onlinedocs/gcc/x86-Options.html),
[Intel SDM](https://www.intel.com/content/www/us/en/developer/articles/technical/intel-sdm.html),
[AMD system programming manual](https://docs.amd.com/v/u/en-US/24593_3.44_APM_Vol2),
[Multiboot2](https://www.gnu.org/software/grub/manual/multiboot2/multiboot.html),
[QEMU CPU models](https://www.qemu.org/docs/master/system/qemu-cpu-models.html),
and [KVM API](https://www.kernel.org/doc/html/latest/virt/kvm/api.html).

## Userspace thread runtime

The libc runtime provides 1:1 pthread lifecycle, attributes, and keys over
clone/futex and retirement completion. Static and dynamic loaders publish the
same immutable, versioned startup TLS layout; constructors run only after the
initial TCB is registered. Thread identities use generations, and creator pins
cover exit-before-create-return. Join or the detached helper owns reclamation and
must observe kernel completion before removing ordinary stack/TLS mappings.
The helper does not keep a process alive after its application threads finish.
Fork coordinates runtime mapping mutations and rebuilds child ownership while
preserving the caller's identity. It also provides atomic/futex synchronization,
bounded capability-qualified hardware waits, and benchmarks. The IPC work extends
this with backing-object futex identity and process-shared primitives.
The futex hash mixes full keys to avoid aligned-object bucket concentration.
Atfork/libc fork recovery includes the Bash libc state domains. See
[synchronization and measurements](synchronization.md) and
[userspace contracts](userspace.md#thread-runtime) for POSIX behavior,
resource bounds, raw-clone interoperability, and supported API limits.

Ordered atfork and explicit libc lock ownership across fork include
repair of vanished once initializers before stack reclamation. Read
[the lifecycle audit](userspace.md#atfork-and-libc-lifecycle)
before adding shared libc state. Opt-in thread accounting samples dispatch
intervals locally and exports current-thread snapshots through checked copyout;
SELF_TESTS=0/PERF_TESTS=0 omits the fields and accounting. It measures guest
scheduled time, including IRQ/kernel work and host descheduling, not host CPU
residency. Queue ordering, placement, affinity and scheduling quanta are unchanged.


## Shared IPC ownership

Backing objects own demand-populated frames independently of mappings and files.
Mapping backings retain maximum permissions through split/fork, constraining
mprotect and write sealing. Shared futex keys retain the original object and word
through unmap/remap. Quiescent named-object resize excludes every mapping backing
and retained futex key, atomically adjusts quota/geometry, and frees detached frame
ownership afterward. Active mapped-object truncation is not yet supported.

SysV attachment metadata belongs to Space and retains segment metadata separately
from mapping backing. Fork copies attachments only after successful VM cloning;
rollback never publishes child attachment counts. Whole removal drops attachment
ownership after page retirement; partial SysV unmap is rejected. No IPC metadata
lock spans a topology acquisition. Object page locks nest below space page domains.
Per-object short locks serialize queue metadata; namespace/table locks cover only
lookup/publication except the explicitly sleeping named-memory create transaction.
See docs/ipc.md for exact quotas, acceptance points and compatibility limitations.

### Scalable task identity and retirement

Sparse generation-aware PID/TID lookup pins objects under leaf locks. Numeric
identities can be reused only after process, task and group claims all disappear;
terminal generations retire permanently. Intrusive family, waitable-child and
group indexes avoid global snapshots. Broad signal traversal uses bounded lock
holds and an incarnation watermark; concurrently moved members may be skipped.

Off-stack retirement transfers user task ownership into CPU-local intrusive
queues. Pinned ordinary workers drain at most 32 items before yielding and park
on event predicates. The last task owns finalization, with a BSP queue phase for
IRQ controllers before publishing status. No polling timer or process-wide scan
is needed to find cleanup work. See task-scalability-plan.md for
H1, VM and libc scaling limits and qualification evidence.

### System power control

Root-only `reboot`/`shutdown` use the FADT reset interface and uACPI S5. A bounded
registry serializes writable FAT32/ext2 mount lifetimes with filesystem freeze,
flush and clean-state commit. Preparation errors thaw; failures after commit stop
with backing retained. See [power control](power.md) for authority, firmware access,
retained-orphan refusal and the limits of this immediate command interface.

## Optional compatibility views

Init starts the signed `compat-srv` on normal boots. Root consoles receive a
connection directory. Other users need an approved `compat-view` capability
profile to create a view.
Use `compat-run sysctl -n kernel.ostype`, `compat-run cat /proc/cpuinfo`, or
`compat-run sh` to select an isolated process mount namespace. Native threads
share their process view; entry requires one actual task. Fork shares topology,
explicit cloning copies attachments, and filesystem data stays shared. The kernel
implements private/shared/slave propagation; delegated compatibility publication
is fixed to read-only, non-executable `/proc` and `/sys` trees. See
[observation compatibility](observation-compatibility.md) for APIs, bounds, existing-root setup
and validation. This subset does not claim full Linux proc/sys compatibility.

The [capacity audit](capacity-audit.md) identifies remaining software ceilings
in network, device, VM and VFS paths and the tests required to replace them.
