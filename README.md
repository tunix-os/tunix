# tunix

A hobby UNIX-like OS scaffold: mostly C++, x86_64 assembly entry code, and a
mostly monolithic kernel with room for future userspace services.

The kernel boots through GRUB/Multiboot2, prints to VGA and serial, initializes
a physical-page allocator and kernel heap, installs higher-half page tables and a runtime GDT,
TSS, and IDT, discovers ACPI interrupt/timer resources, initializes CPU-local
state and deferred work, brings up local/I/O APICs and timers, starts secondary
CPUs, and enters per-CPU kernel-thread/idle loops. Boot tests exercise real
interrupts, sleeping threads, IRQ affinity, and TLB shootdowns. There is no
userspace or filesystem yet. The current
paging policy requires an x86-64 CPU with NX and PAT support. Physical RAM above
4 GiB is supported; memory and stack guards are enforced through all kernel aliases.

## Build and run

On Debian/Ubuntu, the required tools are available in these packages:

```sh
sudo apt install build-essential binutils grub-common grub-pc-bin qemu-system-x86 python3
make check-tools
make -j
make disk
make run-headless
```

Exit terminal QEMU with **Ctrl-a x**. `make run` opens a VM window and keeps serial
output in the terminal. The hello message appears in both the VM window and the
serial console; `make run-headless` shows only the serial console.
`make qemu` aliases `make run`.

```sh
make help              # all shortcuts
make test              # host memory, ACPI, deferred-work tests with sanitizers
make smoke             # boot raw disk and verify memory/interrupt self-tests
make test-faults       # separate kernels deliberately trigger protection faults
make test-interrupts   # interrupt return, IST stacks, and fatal exception tests
make test-platform    # SMP, Q35 HPET, PM fallback, and sparse APIC IDs
make debug             # start paused with GDB listening on localhost port 1234
gdb build/kernel/tunix.elf
# in GDB:
# target remote :1234
# break kernel_main
# continue
make clean             # remove build artifacts
```

The debug target uses QEMU's GDB endpoint; see the
[QEMU invocation reference](https://www.qemu.org/docs/master/system/qemu-manpage.html).

Native x86_64 GCC/binutils work for this initial freestanding build. To use a
cross toolchain, run `make CROSS=x86_64-elf-`. Assembly uses GNU assembler syntax,
so NASM is not needed. Settings live in `mk/config.mk` and `mk/qemu.mk`; examples:

```sh
make disk DISK_SIZE_MB=128
make run-headless QEMU_MEMORY=256M
make smoke QEMU_MEMORY=2G QEMU_CPU=max
make smoke QEMU_MEMORY=5G QEMU_CPU=max,pdpe1gb=off
make smoke QEMU_CPUS=4
python3 tools/smoke.py --disk build/images/tunix.img --machine q35 --cpus 4
python3 tools/smoke.py --disk build/images/tunix.img --machine pc,hpet=off --cpu EPYC
make debug GDB_PORT=1235
make disk LOG_LEVEL=3                          # debug logs (0=error .. 4=trace)
make disk BUILD_DIR=build/quiet LOG_LEVEL=0 SELF_TESTS=0
make smoke FORCE_XAPIC=1 FORCE_COUNTDOWN=1 FORCE_REFERENCE_CLOCK=1
```

Debug messages use `[info] cpu=0 component: message`. Routine logs run outside
hard IRQs; interrupt handlers record counters. Changing build controls rebuilds
the kernel automatically. Forced backends must be supported; an active
firmware x2APIC mode is never forcibly downgraded.

Kernel threads support SMP preemption, CPU affinity and migration, per-CPU FIFO
round-robin queues, idle stealing, and a 5-ms quantum when work competes.
Wait queues, timed mutexes/completions, joins, and per-CPU deferred workers use
protected thread lifetimes and guarded stacks. FP/SIMD is enabled, with eager
extended-state preservation on switches and interrupt entry. Allocation and
mapping updates work concurrently on all CPUs, with acknowledged TLB invalidation
before reclamation. VM regions and physical allocator shards have independent
locks. Batched shootdowns and frame preparation run outside VM locks; per-CPU
frame caches, heap pools, and a sharded ownership index reduce shared traffic. The current limits are 16 CPUs and 64 threads, including
one permanent deferred worker per CPU.

Isolated userspace processes, PCI/MSI, and CPU hotplug remain future work.
QEMU TCG validates xAPIC/countdown and HPET/PM paths; x2APIC and TSC-deadline
paths still need validation on KVM or physical hardware.

The image is recreated when requested, so size overrides take effect. Outputs
are `build/kernel/tunix.elf` (with symbols), `build/kernel/tunix.map`, and
`build/images/tunix.img` (64 MiB by default). Bytes after the kernel are unused
space reserved for future disk contents.

## Source layout

```text
kernel/
  arch/x86_64/    Boot/SMP, GDT/TSS/IDT, APICs, clocks, context switches, paging
  drivers/       Working VGA text and COM1 serial consoles
  firmware/      Validated ACPI topology and interrupt/timer resource discovery
  irq/           Allocation-free deferred work and indexed software timer heap
  include/       Kernel interfaces
  mm/            Boot memory map, physical-page allocator, heap, memory self-tests
  proc/          Process ownership, preemptible threads, FP/SIMD context tests
  fs/            VFS stub
  sys/           Syscall stub
  ipc/           IPC stub for future services
include/tunix/   Reserved shared kernel/userspace ABI
userspace/
  init/          PID 1 stub
  libc/          libc/syscall wrapper stub
  sh/            Shell stub
  services/      Future userspace services
mk/              Build, image, and QEMU Makefile fragments
tools/           Raw disk builder and QEMU smoke check
docs/            Design and raw disk layout
tests/           Host memory, firmware-parser, and deferred-work tests
build/           Generated artifacts (ignored by Git)
```

`kernel/Makefile` and `tools/Makefile` delegate to the root build.
`userspace/Makefile` is a placeholder; userspace source is not built or run yet.
See [docs/design.md](docs/design.md) for boot details and scaffold boundaries.

Process/thread foundations include explicit kernel process groups, stable
PIDs/TIDs, reference-protected reclamation, a separate FIFO policy, and nested
preemption exclusions. IRQ-return preemption preserves the interrupted frame,
extended state, and TLS bases. Ordinary kernel C++ may use SSE2/FP; optional
AVX/AVX2 and AVX-512 code is gated by runtime capabilities and enabled state.

`make test-xstate` tests real non-yielding SMP threads, FP/vector patterns, nested
interrupts, cross-CPU migration, TLS, compiler-generated arithmetic, and forced
backend fallbacks. `make test-platform` also exercises timed waits, affinity
changes while blocked, worker preemption, stealing, and concurrent allocation.
`FORCE_FXSAVE=1`, `FORCE_XSAVE=1`, and `FORCE_MSR_TLS=1` select diagnostic paths;
`SCHED_DEBUG=0` disables optional lock-owner and queue-membership checks. Live
AVX-512 testing still needs capable hardware/emulation. See [the design](docs/design.md)
for the Zen 1/Skylake contract, current limits, and remaining scheduling work.
