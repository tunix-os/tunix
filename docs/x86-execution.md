# x86 execution and protection

## CPU and compilation contract

Every BSP/AP passes a generic, general-register-only CPUID gate before entering
modern compiler-generated C++. Admission is feature-based, using the common
Zen 3/Tiger Lake-class feature set: the hardware part of x86-64-v3 plus APIC, NX, PAT,
RDTSCP, FSGSBASE, CLFLUSH, CLFLUSHOPT, CLWB, XSAVEOPT, XSAVEC,
ADX, AES-NI, PCLMUL, SHA-NI, SMEP, SMAP, INVPCID, PKU, and CET shadow stacks.
RDPID is also part of the intended Tiger Lake/Zen 3 minimum, but the current
`cpu_policy.hpp` admission mask does not yet enforce it. This is an implementation
gap, not a checked capability on which code can currently rely unconditionally.

Admission covers the native userspace compiler flags even when the kernel
chooses another instruction for its own work. A VM must expose these features
on every vCPU. Privileged XSAVES is optional.

PKRU storage (XCR0 component 9) is required. Kaby Lake lacks CET. OSXSAVE is configured by the kernel and is
not a hardware admission bit. CPU family names do not substitute for checks.
Older CPUs missing any required feature stop with a serial diagnostic.

SMEP/SMAP
are required by admission and enabled on every CPU. Always-on KPTI uses paired
roots, with supervisor-only entry code/data/stacks in the restricted user root.

Ordinary kernel C++ uses `-mgeneral-regs-only`. After admission, the compiler may use
BMI1/BMI2, POPCNT, LZCNT, ADX and MOVBE. `KERNEL_TUNE` controls scheduling/tuning without
changing admission; its default is `generic`. SIMD tests are isolated translation
units. `make check-gpr` checks the production objects for FP/SIMD instructions.
The build uses the kernel code model, no red zone, no host libc/libstdc++, no
exceptions/RTTI, and no global constructors. Heap allocation is explicit through
`memory::allocate`; allocating global `new`/`delete` are not provided.

| Facility | Policy |
| --- | --- |
| AVX/AVX2, optional AVX-512 | Explicit code only; CPUID and enabled XCR0 state gate use |
| Extended-state saves | Use XSAVEOPT by default. Diagnostic builds can force XSAVEC or plain XSAVE. |
| FSGSBASE | Used for FS switching; diagnostic MSR fallback remains available |
| PCID/INVPCID | PCID optional, INVPCID mandatory; per-CPU kernel/user tags 0/1, invalidated before reuse |
| CLFLUSHOPT | Explicit gated helper, CLFLUSH fallback, completion fence |
| PREFETCHW | Explicit gated helper, PREFETCHT0 fallback |
| MONITOR/MWAIT or MONITORX/MWAITX | Shallow idle only, with ARAT and IF-enabled wakeups |
| x2APIC / TSC deadline | Optional independently validated controller/event backends |

IOMMU table publication and Intel scanout use `flush_cache_range` on stable,
mapped RAM. Each page uses the executing CPU's CLFLUSH granularity, falling
back to eight-byte steps for invalid geometry. A fence completes each page
before migration can resume. Callers still own device invalidation and
completion. A cache flush alone gives no persistent-memory guarantee.

Prefetch helpers are available for measured use.
The kernel does not indiscriminately prefetch every allocation. PCID setup is
per CPU: full roots use tag 0 and restricted roots tag 1. User tags are invalidated
before scheduler reuse; entry/exit uses no-flush only with PCID. No-PCID machines
flush on both root transitions. INVPCID also accelerates context-0 invalidation
without PCID. Multiple cached process pairs remain future work. No global PTEs are used.

## Boot and protection

BIOS loads GRUB from raw sectors; UEFI loads x86-64 GRUB from an EFI System
Partition. Both load the same ELF64 kernel using the Multiboot2 i386 handoff.
GRUB must terminate EFI boot services; a live-services tag is rejected.
No EFI entry stub or runtime-service calls are used.

The bootstrap identity map
covers the 32-bit handoff address range (4 GiB); initial allocator metadata
still uses RAM below 1 GiB. Loaded kernel pages and the retained boot block
receive explicit protected direct aliases even when EFI marks them reserved.
The AP trampoline selects a usable, unoccupied page below 0x90000 rather than
assuming 0x8000 is free; its GDT and far-jump addresses are patched before SIPI.

### Kernel placement

GRUB enters the fixed protected-mode stub. It creates temporary low and high
mappings, enters long mode and admits the CPU. Before switching stacks it
draws independent RDSEED values, using RDRAND on CPUs without RDSEED.

| Region | Placement and lifetime |
| --- | --- |
| Runtime text, data and bootstrap kernel stack | Slide together in 2 MiB steps within the negative 2 GiB kernel code model. |
| Physical image | Choose among disjoint slots in the 4 GiB bootstrap identity map. Exclude modules, boot data, framebuffer and reserved holes. EFI requires conventional write-back RAM. Keep the loader placement when no slot qualifies. |
| Low stub and fixups | Reclaim after permanent paging takes over. The link checks every absolute fixup and verifies the runtime bytes against the first link. |
| Direct RAM map | Begins at `0xffff800000000000`. The high VGA alias stays fixed. |

The boot log reports placement status without addresses. Missing early entropy
keeps the linked layout. Normal [userspace placement](process-address-space.md)
independently requires seeded Fortuna. `KASLR` controls the virtual slide.
`KASLR_PHYSICAL` follows it unless explicitly set. Both default to 1. A
separate first 2 MiB leaf preserves early VGA even with physical placement
alone. Fixed direct-map and arena bases keep RAM conversion, guard ranges
and page-table sharing independent of the slide.

| Diagnostic | Use |
| --- | --- |
| `KASLR=0` | Link-address debugging and qtest fixtures that sample raw kernel counters. |
| `KASLR=1 KASLR_PHYSICAL=0` | Exercise high-half fixups with the loader's physical placement. |
| `KASLR=0 KASLR_PHYSICAL=1` | Relocate physical backing while keeping virtual addresses fixed. |
| `test-kaslr` and `test-kaslr-uefi` | Boot all four combinations and require each enabled axis on a guest with native randomness and eligible RAM. |

A fatal exception inside the runtime image prints `link-rip` alongside
the saved instruction pointer. Run `addr2line -fC -e build/kernel/tunix.elf ADDRESS`
with that value and the ELF from the same build.

NX and CR0.WP enforce RX text, read-only/NX data, writable/NX ordinary storage,
and unmapped guards through kernel aliases. The direct map uses suitable 1 GiB
or 2 MiB leaves and 4 KiB leaves at holes and protection boundaries. Physical
address width and RAM coverage are validated.

RAM above 4 GiB is supported;
physical allocator metadata initially comes from the low bootstrap window.
Boot diagnostics use COM1 and the firmware display. The framebuffer has its
own supervisor mapping and is excluded from allocator ownership. The native
console can take over after a display driver prepares scanout. See the
[display contract](display-contract.md) and [terminal renderer](terminal-screen.md).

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

| Kernel operation | Register ownership |
| --- | --- |
| [SHA-256](crypto-provenance.md#sha-256-execution-paths) | The assembly routine saves XMM0–8 on the current stack. |
| [Repeated VM pages](vm-pages.md#compressed-store-foundation) | The scanner saves XMM0–3 after a scalar prefix check. |
| [Fortuna output](random.md#acceleration-and-validation) | ChaCha borrows the full enabled state using a per-CPU slot. |
| [ext4 CRC32C](ext4.md#implementation-map) | The SSE4.2 CRC instructions operate on general registers. |

The two XMM routines use legacy encodings to leave upper YMM/ZMM lanes intact.
`check-gpr` checks each assembly object for unexpected register use, VEX/EVEX
vector instructions and outgoing calls. Interrupts remain enabled if the caller
enabled them. Each routine restores the caller's registers and wipes its
spill before releasing preemption.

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
alignment. XRSTOR accepts both.

The BSP selects the format, mask, and size, and
APs validate the exact common layout. Enabled state includes x87/SSE, AVX when
available, all dependent AVX-512 components when enumerated, and PKRU (component 9).
MPX, AMX, and supervisor XSAVE state are excluded.

User and kernel SSPs have explicit
context-switch ownership. CET policy is
immutable per CPU, avoiding redundant policy MSR writes on switches. FXSAVE diagnostics preserve PKRU
separately at offset 512 in a 576-byte image. Thread, idle, and signal images
follow the admitted CPUID layout.

The canonical reset image contains only the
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
start with one 4 KiB page resident. CPU shadow pushes and signal delivery can grow the
chain one sealed, charged page at a time. Private fork copies the surviving
thread's resident pages. Shadow-stack COW and public coroutine APIs remain
future work.
Native setjmp/longjmp use a bounded same-thread kernel continuation restore that
also retires abandoned signal frames; see [userspace.md](userspace.md).
IPC message delivery never transfers an SSP; shared memory cannot grant executable
mappings or shadow-stack aliases.
