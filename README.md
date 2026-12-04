# tunix

A mostly C++ UNIX-like hobby kernel for the common AMD Zen 3 / Intel Tiger Lake
feature baseline, with x86_64 assembly entry code and isolated userspace services.
Tunix targets fast consumer desktop systems, combining monolithic performance
with experimental microkernel/exokernel service isolation. Scalability, practical
security with low overhead, and modern x86 acceleration guide the design; it is
not a mission-critical OS. VFS, filesystems, page cache and block drivers remain
in kernelspace. See [project priorities](docs/design.md#project-priorities) for
tradeoffs and the implemented Linux-style buffered-I/O policy.

GCC full LTO defaults on for `make demo` and non-debug performance profiles;
development builds default off. Independent `USER_LTO` and `KERNEL_LTO` controls
are described in [build optimization](docs/build-lto.md).

It boots through BIOS or UEFI GRUB, prints to VGA text or an RGB framebuffer
and serial, and runs
preemptible SMP kernel/user threads with protected memory and APIC timers.
Userspace supports COW fork, clone, exec, exit/wait, targeted futex waits, basic POSIX-oriented signals,
a native POSIX-oriented pthread lifecycle/TLS/key and private/shared synchronization subset,
and a driver-thread IRQ API. Userspace main stacks grow on demand under configurable `RLIMIT_STACK` limits;
see [stack policy](docs/userspace.md#userspace-stack-policy).
Memory uses demand paging, concurrent page domains,
SMEP/SMAP, always-on KPTI, and kernel/userspace CET shadow stacks. INVPCID and
PKU are required; PKRU is preserved per thread. The loader supports static/dynamic PIE, startup TLS
and layout randomization with [documented entropy admission](docs/random.md).
Dynamic libraries use demand-paged immutable sources, sharing clean cache pages
across processes and making relocation/data writes private through COW. Cold
canonical image pages can be reclaimed and faulted back through their retained
source leases. Cold private and ordinary shared pages use a default-on,
[VM-integrated compressed store](docs/vm-pages.md), with runtime limits and
accounting; disk swap is not implemented. CPU-local EEVDF is the default scheduler, with 50-us
bounded dispatch protection and bounded LLC peer assistance.
`SCHED_LLC_ASSIST=0` retains the CPU-local baseline.
`SCHED_POLICY=eevdf-shared` enables the experimental shared-LLC H2 policy.
`SCHED_POLICY=fifo` retains the simple FIFO policy for experiments; see [the scheduler comparison](docs/scheduler-comparison.md)
for validation, benchmark results and remaining LLC policy work. A kernel VFS
provides an immutable embedded root and devfs; PS/2 keyboard input feeds a signed userspace canonical/noncanonical terminal service.
In the QEMU demo, terminal-srv draws antialiased Fira Code into a protected
virtio GPU surface. The default 1080p console fits 240 columns by 67 rows. Use `make demo TERMINAL_FONT_SIZE=20` to change the font
size or `make demo QEMU_GPU=0` for firmware rendering. Building the font
requires Python with Pillow (select the interpreter with `FONT_PYTHON`).
See the [native console](docs/terminal-screen.md#native-virtio-console).

Opt-in [USB support](docs/usb.md) adds protected kernel xHCI transport, userspace HID
interpretation and a private shared link to that terminal service. The kernel
also supports USB Bulk-Only storage and ext2 root on an admitted controller.
The [hardware survey USB](docs/hardware-survey-usb.md) pairs a Linux firmware inventory with Tunix boot evidence.
Eligible foreground programs use [direct shared terminal I/O](docs/terminal-direct.md)
through libc, with kernel-controlled lifetime and mediated fallback.
Copied channels, pipes, poll/select, [Unix sockets](docs/ipc.md#pathname-unix-sockets),
scoped services, shared-memory rings and initial POSIX/SysV IPC subsets are
implemented. Writable ext2/FAT32 and an opt-in disk root are implemented.
Ext2 supports pathname sockets and named FIFOs.
[Native BusyBox](docs/busybox-port.md) supplies `sh` and common commands such as
`ls`, `cat`, `cp` and `grep`. `make run` embeds the reviewed applets and starts
interactive ash on the PS/2 terminal. `make run BASH=1` selects the optional
[native Bash port](docs/bash-port.md); `BUSYBOX=0` (or legacy `BASH=0`) selects
keytest. Fresh ext2 root images install the same BusyBox suite without rewriting
existing images. `make test-busybox-default` validates normal shell startup.
Native `ps` reports process identity, CPU time and RSS. `top` refreshes interactively
on a terminal (`q` quits, `P`/`M` select CPU/memory sorting); `top -b -n 3` prints
batch samples. See [process observation](docs/process-observation.md) and the
[userspace terminal screen](docs/terminal-screen.md) for semantics and limits.

`lscpu`, `lspci`, `lsblk` and `lsusb` expose [native hardware inventory](docs/hardware-observation.md)
in text or `--json` form. Block output covers registered disks and owner-published
partition/mount metadata; USB output covers managed xHCI devices. Observation grants no device-control authority.

`sntp` queries network time from `pool.ntp.org` by default. With administrator
authority, `sntp -s` adjusts UTC once and `sntp -Ds` runs periodic synchronization
in the foreground. See [Wall-clock adjustments and SNTP](docs/fast-clock.md#wall-clock-adjustments-and-sntp).
The demo disk also includes runit for [ordinary daemons and cron](docs/daemons.md).

`httpget` streams plain HTTP files to disk; see [downloads and QEMU NAT setup](docs/httpget.md)
for fetching into `/home`, numeric address overrides and ISO-sized root images.

Native `mount`, `umount` and `df` provide [scoped filesystem administration](docs/mount-filesystems.md).
On disk boots, embedded init reads `/etc/fstab`, runs the requested checks offline, and mounts the configured filesystems.

Root-only `reboot` and `shutdown` provide immediate [ACPI power control](docs/power.md),
with writable filesystems frozen and flushed before reset or S5.

Persistent roots support [local accounts and authenticated console logins](docs/multi-user.md)
through signed `user-srv` and a clean init-started login worker. Fresh normal
images provision an administrator with direct root login locked; `make demo`
prompts for login. Enter `root` and press Enter at the password prompt.
Alt-F1–F4 selects four independent text VTs.

Pseudo-terminals use `/dev/ptmx` and `/dev/pts/N`; `ptyrun [program]` runs an
independent shell/application terminal through `terminal-srv`. See [PTYs](docs/pty.md).

Core userspace subsystem services use `-srv` names (`terminal-srv`, `input-srv`);
device-specific drivers use `-drv` (`e1000e-drv`, `edu-drv`). Ordinary daemons may use
the conventional `d` suffix. Core services install in `/sbin`, device drivers in
`/usr/libexec/drivers`; these paths organize executables without granting authority.
See [service naming](docs/service-identity.md#executable-naming)
for the complete inventory and existing-root upgrade notes.

[Tpkg](docs/tpkg.md) manages live package transactions and signed repositories.
Fresh demo images include tpkg and register the base and selected ports.
The system inventory records `tunix-core`, `tunix-drivers-base`, and native
command-line tools in `tunix-tools`. The `tunix-base` metapackage selects
the standard installation.
The host frontend builds from pinned sources, replays exact binary lockfiles,
and publishes signed repository snapshots.

The [native ports framework and C SDK](docs/ports.md) build selected packages
against Tunix's static/shared libc. `make sdk` exports relocatable target tools,
headers and libraries. `make demo` includes [GNU Bash](docs/bash-port.md)
with Readline, job control and loadable builtins at `/usr/bin/bash`. `make test-sdk` and `test-sdk-uefi`
exercise real disk-installed SDK programs and loadable modules in Tunix.
`make demo` includes [GNU coreutils](docs/coreutils-port.md) and the
[archive/text utility profile](docs/archive-tools.md):
coreutils supplies 89 native commands, alongside compression, archive, search,
editing and comparison tools under `/usr/bin`, with shared libraries, ACL support
and installed manuals. [Ncurses, Readline, bc and zsh](docs/terminal-userland.md)
provide terminal libraries and the disk-default interactive shell. [Vim](docs/vim-port.md)
adds a native terminal editor with syntax, help and persistent undo support.
[OpenSSL, curl and Wget](docs/https-ports.md) provide native HTTPS with a pinned
Mozilla CA bundle and IPv4/IPv6 support. The demo also includes the
[native C and C++ toolchain](docs/native-toolchain.md), GNU Make, headers and
link libraries. BusyBox
remains `/bin/sh` and the embedded recovery command set; `PORTS=` selects
the bootstrap-only demo. `make test-coreutils[-uefi]` and `make test-userland-tools[-uefi]` qualify the packages.

[NVMe storage](docs/nvme.md) shares the kernel block/cache/filesystem interfaces
with AHCI. `make demo ROOT_TRANSPORT=nvme` selects a virtual NVMe ext2 root.
Ext2 buffers ordinary data and metadata in bounded publication batches; explicit
`fsync` completes per-inode data/metadata dependencies, with a full-mount fallback
when dependency ownership is unknown or exceeds the bounded ledger. FAT32 retains
synchronous structural edits. `make demo FS_SYNC=1` forces synchronous writes for
diagnostics. Reusable operation buffers, range mapping and bounded asynchronous
cache windows serve both block backends; completion never cleans a newer dirty
version. See [cache contracts](docs/vm-cache.md),
[durability and errors](docs/writable-filesystems.md) and
[current storage measurements](docs/storage-benchmark.md#follow-up-stage-5-qualification-and-peer-refresh).

Representative QEMU guests default to 8 GiB. The file cache grows into spare
RAM and releases pages under pressure. `make test-cache-scale` checks both
directions with a 1 GiB file. `make benchmark-compile` measures how native
CMake compilation scales from one to 24 jobs using the packaged toolchain.
See the [workloads and measured times](docs/vm-cache.md#compilation-and-memory-pressure-qualification).
Use [`make benchmark-apps`](docs/app-benchmarks.md) for OpenSSL, C-Ray, CoreMark,
7-Zip and Stockfish in a dedicated guest.

For a normal user session, run `make demo`. GRUB requests 1920×1080 over UEFI,
with 1280×720, 800×600 and firmware-selected fallbacks. Use e.g.
`make demo UEFI_GFXPAYLOAD=800x600x32,auto` to change the firmware boot mode. The subsequent native console uses the size
advertised by the virtual monitor (`QEMU_GPU_WIDTH` and `QEMU_GPU_HEIGHT`).
Run `displayctl list` in the guest to see the current mode. As root, run
`displayctl set 1280x720` to switch modes live and resize the GTK window.
Demo builds a production profile under
`build/demo`, recreates `build/demo/data/root.img` on every launch, and boots zsh
on that fresh 16 GiB ext2 root (`ROOT_SIZE_MB=16384`, overridable). The formatted disk is checked against the shared recovery
inventory, including every native program, BusyBox alias and library. ACPI/PCIe discovery, IOMMU protection, kernel AHCI,
and signed terminal/NIC services remain enabled. Demo defaults to QEMU NAT and
acquires its address, gateway and DNS using DHCPv4. `DEMO_DHCP=0` selects the
static IPv4 NAT policy. Fresh NAT roots also enable IPv6 router discovery and
SLAAC. After creating a guest account with `useradd -m alice` and `passwd alice`,
connect from the host with `ssh -p 2222 alice@127.0.0.1`. See the
[demo SSH setup](docs/openssh.md#from-the-host-into-a-demo-vm) for port and host-key settings.
`QEMU_NETWORK=isolated` selects the isolated hub.
Boot self-tests, scheduler debug
checks, benchmarks, and the root mutation fixture are disabled; normal info/error
logs and runtime safety checks remain. Focus the QEMU window to type commands.
`DEMO_BUILD_DIR`, `DEMO_ROOT_IMAGE`, and normal `QEMU_*` settings can be overridden;
for example, `make demo QEMU_CPUS=2`. Each demo launch replaces the selected image,
including an overridden `DEMO_ROOT_IMAGE`; files from the previous demo are lost.
Use `make run ROOT_DISK=1 ROOT_IMAGE=/path/to/root.img` for a persistent root instead.

Exit a disk-root session with `shutdown` (or `/recovery/bin/shutdown` on older
images), then close QEMU after the guest powers off. Closing the VM directly
leaves ext2 marked dirty even after `sync`. On fresh roots the next boot runs
embedded `e2fsck -p` before mounting. Problems requiring manual intervention
leave the recovery console available. See [fstab and boot checks](docs/mount-filesystems.md).
With the VM stopped, `make demo-check` checks this exact image and
`make demo-repair` runs offline e2fsck without recreating it. Back up valuable data
before repair. Both shortcuts honor `DEMO_BUILD_DIR` and `DEMO_ROOT_IMAGE`;
plain `make root-repair` targets the separate `build/data/root.img` by default.

The bundled `/bin/service-demo [copied|shared|both]` exercises the reference service.
`SERVICE_DEMO=1` runs it before the normal shell/keyboard program;
`make -j2 test-service-demo` validates its production profile (also `test-service-demo-uefi`).
`make -j2 benchmark-service` records pinned copied/shared baselines and mixed-client
progress/latency; see [service measurements](docs/service-benchmark.md).

An opt-in [kernel block/AHCI backend](docs/storage.md) now supports isolated virtual
data disks, asynchronous reads/writes and cache flush. Owning VFS paths and
[bounded namespace/cache foundations](docs/vfs-foundations.md) are in place,
including kernel link/unlink/rename and reserved writeback resources. Disk
partition discovery and read-only MBR/GPT views with enforced media write exclusion
are implemented. [FAT32](docs/fat32.md) provides long names and fragmented files;
[ext2](docs/ext2.md) provides native ownership/modes, access ACLs, hard links
and confined symlinks. Both support writable mounts. Normal `make run` retains
the embedded root; `make demo` selects ext2. [Disk executable snapshots](docs/disk-exec.md) support
static/dynamic programs with stable main/interpreter/DSO bytes. Public mutation syscalls, native ACL updates and privileged exec are implemented;
see [writable filesystems](docs/writable-filesystems.md).

Device-protection work is in progress. Normal boot uses `PCI_DISCOVERY=auto`
and a persistent uACPI runtime: ACPI-mode/namespace initialization, controlled
live regions, firmware reservations, conservative `_OSC` queries and SCI events.
The PCI scanner itself remains read-only. `ACPI_RUNTIME=0` selects discovery-only
operation; `ACPI_HARDWARE=0 ACPI_RUNTIME=1` retains the restricted interpreter.
Complete discovery also publishes an immutable device catalog and builds generic
firmware-root/bridge resource accounting. Trusted acquisition providers reserve
known extents before quiescence; IOMMU initialization requires whole-unit handoff.
Physical-platform assignment remains gated. The explicit laboratory can acquire known
EDU resources and coordinates live SCI delivery across VT-d remapping. The
variable-sized pci-testdev acquisition fixture retains its discovery-only profile.
`make -j2 test-acpi-hardware` (also `-uefi`) validates generic adapters with Q35 and
i440FX golden fixtures. `test-acpi-storm` exercises bounded SCI containment.
`IOMMU_LAB=1` adds
kernel-owned Intel/AMD DMA isolation tests; `IOMMU_INTERRUPT_LAB=1` adds strict MSI,
IOAPIC and compatibility-interrupt isolation tests with the maintained QEMU fork.
`IOMMU_USER_LAB=1` adds scoped userspace EDU grants and a confined DMA/IRQ service
with copied/shared requests, revocation, quarantine and retained-resource accounting.
AMD-Vi supports ordered completions and interrupt remapping; see
[AMD validation](docs/amd-validation.md) and the
[device-protection stages](docs/device-protection.md) for coverage and limits.

The [ACPI/PCI runtime](docs/acpi-pci-runtime.md) also supports a bounded port-I/O
embedded controller, assigned PCI INTx link resolution/shared kernel handlers,
and opt-in bridge/BAR allocation through a reviewed virtual-platform provider.
Physical assignment and native `_OSC` hotplug/power ownership remain gated.

Build-approved service identity uses Ed25519 signatures and SHA-512 ELF digests.
The kernel verifies embedded init, EDU/NIC driver and terminal-srv images before userspace starts;
this establishes identity without adding permissions. Compiled role ceilings are
validated at boot. Controlled service launches bind roles to process/image lifetimes
and enforce instance and resource limits. The controlled EDU hardware entry uses
restricted DMA/IRQ grants and a private instance-bound endpoint in the qualified
VT-d fixture; quarantine retains role charges. See the kernel-first
[service authority plan](docs/service-identity.md). Build keys remain host-only
under BUILD_DIR and survive incremental builds. OpenSSL 3.x is required for host
signing; the freestanding kernel uses vendored Monocypher verification.

## Build and run

On Debian/Ubuntu:

```sh
sudo apt install build-essential libssl-dev binutils openssl grub-common grub-pc-bin python3 python3-venv \
  curl xz-utils zstd lzip texinfo ninja-build pkg-config libglib2.0-dev libpixman-1-dev libgtk-3-dev
git submodule update --init -- busybox
make qemu-build
make check-tools
make -j
make run
```

`make run`, `make run-headless`, and `make debug` default to **`-cpu host,migratable=off -accel kvm`**.
KVM must be available and accessible; these targets do not silently fall back.
The guest must satisfy the CPUID feature contract even when launched with host
features. Normal launches use `QEMU_WAIT=auto`, selecting MWAITX with
`cpu-pm=on` on MWAITX hosts and WAITPKG with `cpu-pm=off` otherwise. Explicit
`mwaitx` and `waitpkg` profiles require QEMU and KVM to expose that feature.
Native MWAITX requires KVM exit-disable support and blocks migration.
Libc AUTO prefers execution-qualified MWAITX, then WAITPKG, with PAUSE/futex
fallback. WAITPKG-backed mutex/RW acquisition uses PAUSE/futex following pinned
N100 comparisons; event waits retain hardware waits. All waits are bounded;
one-CPU guests promptly park.
Performance runners require successful guest execution qualification.
Dedicated fault and fallback tests can still mask features explicitly.
Exit terminal QEMU with **Ctrl-a x**. `make qemu` aliases `make run`.

Normal BIOS/UEFI launches use Q35 with a split IRQ chip and `QEMU_IOMMU=auto`
(AMD-Vi on AMD hosts, VT-d otherwise). The default `IOMMU_BOOT=1` kernel
initializes the reviewed virtual platform with default-deny DMA and remapped
interrupts. Interactive targets add one reviewed e1000e NIC and start its confined,
signed userspace service; `nic-info` uses the inherited connection directory.
Init starts `network-srv`, applies `/etc/network/interfaces`, and passes socket-use
context to the shell. Use `ip`, `ifquery`, `ifup` and `ifdown`; see
[network configuration](docs/network-configuration.md). The virtual hub has no
host network backend. `QEMU_NIC=0` omits the NIC but preserves loopback sockets.
Use `QEMU_IOMMU=amd`
or `intel` to select a backend, `QEMU_IOMMU=none` to omit the virtual unit, or
`IOMMU_BOOT=0` to retain discovery without activation. Physical handoff remains
gated. See [normal IOMMU boot](docs/device-protection.md#normal-virtual-platform-runtime)
for the platform contract, fault policy and validation commands.

Building local **QEMU v11.1.2 is a prerequisite** for running or testing the OS.
`make qemu-build` builds the `qemu/` submodule with x86-64
KVM/TCG and GTK support, preserving initialized checkouts and local patches.
The maintained `tunix_dev_patches` branch is based on v11.1.2 and includes the
VT-d compatibility-interrupt correction required by D4. The superproject pins a
tested, published fork commit; `git submodule update --init -- qemu` retrieves it.
Update the fork deliberately, validate it, push its commit, and then record the
new superproject gitlink. Do not use an untested moving branch as a test dependency.
The fork also includes guarded MWAITX passthrough and AMD-Vi correctness fixes.
The first build needs network access for QEMU's build dependencies.
Set `QEMU_BUILD_JOBS=4 make qemu-build` to limit parallelism (default: 8).
Repeated invocations reuse compiled objects. When migrating from the old tarball
source, the script preserves the old build as `build/tools/qemu-build.previous.*`
and creates a fresh build against the submodule.

All Makefile VM targets use `build/tools/qemu-build/qemu-system-x86_64`, even with
alternate `BUILD_DIR` values; a `QEMU` environment/command-line override cannot
select the system emulator. Direct Python test runners default to the same path.
Nothing is installed system-wide. `make clean` removes the default `build/` tree,
including QEMU build artifacts (the submodule remains); run `make qemu-build` again afterward. Cleaning an individual
variant, such as `make clean BUILD_DIR=build/production`, preserves the shared tool.

CET execution also requires a KVM host exposing shadow stacks, PKU, and INVPCID.
Kaby Lake lacks CET and is not supported.

Smoke/fault/platform tests now use KVM and `host,migratable=off`. TCG is retained
for intentional CPU rejection tests; it is not CET execution coverage.

```sh
make help
make test                            # host tests with sanitizers
make check-gpr                       # enforce production GPR-only objects
make test-baseline                   # reject missing minimum features
make test-platform                   # SMP, firmware/timer variants, high RAM
make test-faults test-interrupts      # protection faults, IST and register return
make test-xstate                     # state preservation and forced backends
make test-kvm                        # common TSC, TLB/wake tests and forced fallbacks
make test-kvm-monitor                # native monitor waits; explicit KVM cpu-pm opt-in
make test-userspace                  # native KVM processes, signals, VFS and real driver IRQs
make test-pthreads                   # pthread lifecycle/TLS within the userspace suite
make test-sync                       # mutex/condition/once/RW/semaphore regressions
make test-thread-runtime             # full stages 1–6 validation matrix
make benchmark-userspace # measured AUTO and forced native waits
make benchmark-userspace             # synchronization samples and host metadata
make test-user-waits                 # native-host hardware-wait helper tests
make test-mwaitx                     # native guest MWAITX timing/store/VM-exit qualification
make test-keyboard                   # inject real PS/2 keys; verify VGA and terminal reads
make test-userspace USER_TEST_CPUS=16 # full userspace suite with SMP stress
make benchmark QEMU_CPUS=2            # host/KVM performance measurements
make debug                           # paused KVM guest, GDB on localhost:1234
gdb build/kernel/tunix.elf
# target remote :1234
# break kernel_main
# continue
make clean
```

If the host is traced, LeakSanitizer may be unavailable; use
`ASAN_OPTIONS=detect_leaks=0 make test` in that environment. ASan/UBSan still run.

QEMU's default `host` model masks invariant TSC to allow VM migration. These
hobby VMs do not need migration between hosts; expose that feature with
`QEMU_CPU=host,migratable=off`. Native monitor waits additionally need the QEMU
`-overcommit cpu-pm=on` opt-in (`QEMU_FLAGS='-overcommit cpu-pm=on'`). The dedicated
KVM tests set these options and verify the selected paths through serial markers.
`make test-qemu-mwaitx` checks guarded exposure and migration refusal;
`make test-mwaitx` requires real CPL3 execution, bounded timing, store wakeups and
native VM-exit behavior on a supporting AMD host. `test-kvm-monitor` checks the
kernel wait paths; mask `monitor` explicitly to exercise MONITORX.

Development uses both the Ryzen 9 9950X (two LLCs and SMT) and Intel N100
(four cores, one LLC, no SMT). Expect either host; check CPU features and topology
before selecting wait backends and affinity. Performance checks use two vCPUs,
sequential runs and no concurrent build/stress. See
[AMD validation](docs/amd-validation.md) and [Intel validation](docs/intel-validation.md)
for host-specific coverage, placement and reproduction. Results from one host
do not qualify the other's performance.
`make test` excludes the CPU-intensive 16-thread queued-spinlock stress test;
run `make test-queued-spinlock` explicitly when that coverage is needed.

## UEFI boot

For physical bring-up, `make -j2 diagnostic-uefi` builds an embedded diagnostic
init and UEFI payload without boot tests or interactive input. See the
[preflight profile and one-time GRUB workflow](docs/diagnostic-uefi.md).

The same kernel ELF supports BIOS and x86-64 UEFI GRUB through Multiboot2.
The existing `make run` and raw-sector BIOS image remain available. For UEFI:

```sh
sudo apt install grub-efi-amd64-bin ovmf dosfstools mtools
make disk-uefi
make run-uefi QEMU_CPUS=2
make test-uefi test-keyboard-uefi QEMU_CPUS=2
```

`build/images/tunix-uefi.img` contains a FAT32 EFI System Partition and a
standalone GRUB at `EFI/BOOT/BOOTX64.EFI`, with the configuration and kernel
embedded. Image creation needs no mount, loop device or host GRUB installation.
This FAT filesystem is read by firmware/GRUB; tunix still uses its embedded root.
BIOS and UEFI currently use separate disk images.

`run-uefi-headless` and `debug-uefi` provide the corresponding terminal/GDB modes.
`OVMF_CODE` and `OVMF_VARS` override the matching firmware files (defaults:
`/usr/share/OVMF/OVMF_CODE_4M.fd` and `OVMF_VARS_4M.fd`). Each VM gets a disposable
copy of the variable store. Use firmware with Secure Boot disabled.

For an existing GRUB-EFI installation, copy `build/kernel/tunix.elf` onto a
filesystem GRUB can read and add an entry like this, adjusting GRUB's root and path:

```grub
menuentry "tunix" {
    insmod all_video
    multiboot2 /boot/tunix.elf
    set gfxpayload=1920x1080x32,1280x720x32,800x600x32,auto
    boot
}
```

The [GRUB mode list](https://www.gnu.org/software/grub/manual/grub/html_node/gfxpayload.html)
tries 1920×1080 first and falls back to an available graphics mode.
GRUB exits EFI boot services and supplies the memory map, ACPI data and
framebuffer. Tunix uses its existing protected-mode entry, then enters long mode;
no EFI stub or runtime-service dependency is needed. A supported RGB framebuffer
(24/32-bit, at least 640x400) provides a full-width text console with 8×16 glyphs (240×67 at 1080p) and a software cursor.
COM1 diagnostics and PS/2 input remain available. Opt-in [USB keyboard support](docs/usb.md)
uses kernel xHCI transport and a signed userspace input service. Secure Boot,
EFI runtime services and accelerated graphics are outside this implementation.
See [boot architecture](docs/design.md#boot-and-protection) for memory contracts.

## Build controls

```sh
make CROSS=x86_64-elf-                # cross compiler instead of native GCC
make disk DISK_SIZE_MB=128
make disk KERNEL_TUNE=znver1          # tuning; does not change required ISA
make disk BUILD_DIR=build/production SELF_TESTS=0 SCHED_DEBUG=0 LOG_LEVEL=0
make smoke FORCE_XAPIC=1 FORCE_COUNTDOWN=1 FORCE_REFERENCE_CLOCK=1
make smoke FORCE_XSAVE=1
make disk FORCE_XSAVEC=1              # requires actual XSAVEC support
make smoke FORCE_FXSAVE=1 FORCE_MSR_TLS=1
make run MONITOR_IDLE=0               # force HLT instead of shallow monitor waits
```

Only one state backend may be forced. Optional features are checked at runtime;
AVX-512 is supported when enumerated and enabled, but is not a minimum requirement.
Ordinary kernel C++ uses general registers plus modern scalar instructions;
explicit SIMD code and opted-in handlers retain eager state preservation.

Outputs live under `build/`: kernel ELF with symbols, link map, and a raw
`tunix.img` disk (128 MiB by default). The kernel starts at LBA 2048 without a
filesystem; space after it is reserved for future disk contents.

## Kernel console

Kernel output supports the 16 VGA foreground colors, mirrored as ANSI colors
on COM1. Debug tags use bright red for error/panic, yellow for warnings, light
cyan for info, light green for debug, and dark gray for trace. Normal message
bodies keep their default color. Smoke tests match text after stripping ANSI
style codes, while displayed serial transcripts retain color.

```cpp
#include <kernel/console.hpp>

kernel::console::printf("frame=%x\n", uint64_t(frame));
kernel::console::printf(kernel::console::Color::light_red, "error: %s\n", reason);
```

The allocation-free formatter supports `%s %c %u %x %p %%`; `%u/%x` take
`uint64_t` and `%p` takes `void*`. It has no width/precision/length modifiers.
Ordinary printf/log records serialize across CPUs after GS initialization;
emergency writes bypass record locking. Colors belong to each write and reset
on serial afterward, so one message does not change another's foreground.

## Layout

```text
kernel/arch/x86_64/   Boot/CPU policy, APICs, clocks, descriptors, paging, state
kernel/mm/           Physical/virtual allocation, heap and scheduling checkpoints
kernel/proc/         Process ownership, EEVDF/FIFO schedulers, preemption and waits
kernel/irq/          Timers and CPU-affine deferred work
kernel/firmware/     ACPI discovery, runtime and embedded-controller support
kernel/drivers/      VGA/RGB display, COM1, PS/2, kernel AHCI and USB/xHCI
kernel/fs/           Kernel VFS, embedded root, devfs and descriptor ownership
kernel/tty/          Terminal authority, service broker and direct mappings
kernel/include/      Kernel interfaces and hardware policies
kernel/tests/        Boot self-tests and opt-in performance measurements
kernel/sys/         Syscall entry dispatch and user interfaces
kernel/ipc/          Copied transports, socket pairs and readiness
include/tunix/       Shared syscall, signal and IRQ ABI
userspace/           Init/libc, native shell integration, signed services and tests
mk/, tools/, tests/  Make fragments, disk/VM tools, host tests
```

`make run` starts BusyBox `/bin/sh`: focus the QEMU guest window and type commands at
`tunix$ `. `make run BASH=0` selects the keyboard test instead.
Backspace edits, Enter submits, Ctrl-U clears the unfinished line, and Ctrl-D
submits it or ends input when empty. Output appears on the boot display and serial. Typing
in the serial terminal does not feed the PS/2 keyboard; headless input can use QMP.

[docs/vfs.md](docs/vfs.md) describes the VFS/device/terminal interfaces, ownership,
service boundaries, keyboard tests and current limits.

[docs/userspace.md](docs/userspace.md) describes the process ABI, ownership,
signal semantics, driver API, validation, and current POSIX limits.

[docs/design.md](docs/design.md) describes the current contracts, limits,
validation coverage, and work remaining. Selected past platform qualification and measurements are consolidated in
[historical notes](docs/historical_notes.md); current wait policy and validation
requirements are in [synchronization](docs/synchronization.md).
TCG throughput is not a hardware performance measurement.

[docs/synchronization.md](docs/synchronization.md) records primitive contracts,
hardware-wait qualification, benchmark methodology, and current measurement limits.

The implemented pthread subset now includes ordered atfork handlers and libc
fork-state recovery. [The lifecycle audit](docs/userspace.md#atfork-and-libc-lifecycle)
describes the supported contract and application responsibilities. Stage-6
benchmarks report lifecycle/TLS costs, guest execution counters and storage peaks.

[The IPC implementation plan](docs/ipc.md) records the native service transports,
security model and current implementation limits. Implemented foundations include FD
rights, credentials/capability mode, bounded channels/pipes, poll/select and UNIX
stream/packet/datagram pairs, bounded descriptor passing, scoped discovery and
service recovery. Shared backing/seals, process-shared synchronization, SPSC rings,
POSIX named memory/semaphores/priority queues and SysV semaphores/messages/shared
attachments have explicit limits documented there; full POSIX compatibility is
not claimed.

Scheduler experiments use `SCHED_TOPOLOGY=1` by default; optional
`SCHED_GROUP_LLC=1` adds measured process LLC placement hints. Set
`SCHED_EXTENDED=1` with scheduler benchmarks for weighted, sustained, shared-data,
streaming, fan-in and affinity workloads. The extended runner defaults to 8 GiB
RAM (`SCHED_COMPARE_MEMORY` overrides it); `SCHED_COMPARE_SMT=1` with
`SCHED_COMPARE_CPUS=8` selects pinned SMT pairs. `make test-scheduler-smp` runs a
sequential KVM functional matrix through 32 CPUs; use a fresh
`SCHED_QUALIFICATION_OUTPUT=build/scheduler-qualification-new` each time.
See [scheduler measurements and limits](docs/scheduler-comparison.md).

Normal boot performs read-only PCI discovery from ACPI roots and MCFG allocations,
then prints a compact ACPI/PCI summary before userspace. `PCI_DISCOVERY=auto`
prefers ECAM and uses checked x86 CF8 access only when MCFG is absent; `off`,
`ecam` and `legacy` are diagnostic overrides. `ACPI_NAMESPACE` follows discovery
unless explicitly overridden. No Q35 identity/layout is assumed by enumeration.
AUTO reports unsupported/incomplete discovery and continues boot; explicit profiles
require complete discovery. The restricted AML profile still rejects operation
regions and does not initialize firmware devices, so some physical roots remain
unsupported. Inventory never authorizes assignment or sizes BARs.

`make -j2 test-pci-discovery` and `test-pci-discovery-uefi` compare inventory with
QMP under no/Intel/AMD IOMMU firmware. `test-pci-pc` and `test-pci-pc-uefi` cover
non-Q35 i440FX AUTO/CF8 discovery. Run VM targets sequentially. Acquisition and
IOMMU takeover mechanisms use firmware-derived resources/scopes; their active
Q35 platform handoff also supports normal default-deny boot; device acquisition
and EDU grants remain explicit opt-in emulator tests. `test-pci-catalog`, `test-pci-resource-plan`,
`test-pci-resources` and `test-iommu-takeover` cover the generic control plane. See
[the current device-protection scope](docs/device-protection.md).

The first [userspace NIC driver](docs/nic.md) targets the Intel 82574L interface
through QEMU e1000e. `make -j2 test-nic` and `test-nic-uefi` exercise raw Ethernet
TX/RX and service replacement under VT-d. The separate `network-srv` implements
ARP/IPv4 and IPv6 ND/SLAAC/ICMP, UDP and TCP behind native socket descriptors,
with DNS and DHCPv4/v6 clients. See [IPv6 and DHCPv6](docs/network-ipv6.md) for
scoped sockets, configuration and the supported endpoint-stack subset. Protected physical
NIC handoff remains gated.

[Platform adapters and controller protocols](docs/platform-drivers.md) describe
where board-specific handoff and firmware quirks belong, including the opt-in
AZW N100 diagnostic provider.

Kernel logs are available to root through `/bin/dmesg`; `dmesg -w` follows new
records with bounded timestamp reordering and explicit loss notices. Structured
retention remains enabled with `LOG_MIRROR=0` (console mirroring defaults on).
See [docs/kernel-log.md](docs/kernel-log.md) for permissions, limits and tests.

BusyBox `less` is available in new images: try `dmesg | less` or
`lspci | less`. It supports paging/search and terminal restoration on quit,
interrupt and suspend/resume, with a bounded cache and visible exhaustion notice.

Demo launches refresh every installed program by replacing their root image.
With the VM stopped, `make demo-update-tools` atomically refreshes the native
inventory/process/log and power commands without replacing user files between launches; the next `make demo` still resets
the disk. New ext2
roots include these commands and `/bin/poweroff -> /bin/shutdown` automatically.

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
[observation compatibility](docs/observation-compatibility.md) for APIs, bounds, existing-root setup
and validation. This subset does not claim full Linux proc/sys compatibility.


## Developer documentation

Run `make docs` (alias `make doxygen`) to generate the API reference, source browser
and Markdown guides at `build/docs/html/index.html`. Doxygen must be installed;
no VM or kernel build is required. `DOCS_OUTPUT` overrides the destination.
Start with [the guide index](docs/index.md), [architecture overview](docs/architecture-overview.md)
and [development workflow](docs/development.md). Public header comments document
caller obligations; subsystem guides retain detailed contracts and validation.

## License

Tunix's original code is licensed under the GNU General Public License, version 2
or (at your option) any later version (`GPL-2.0-or-later`). See [LICENSE](LICENSE).
This grant excludes third-party components, which retain their own licenses and
notices, including submodules and vendored code. Incorporating GPLv2-only code
requires distributing the resulting combined work under GPLv2; it does not
relicense that code as GPLv2-or-later.
