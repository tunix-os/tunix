# Working on tunix

This file gives a fresh development session the project's goals, conventions,
and validation process. Read `README.md`, `docs/design.md`, and the relevant
source before changing a subsystem. Source and Makefiles determine current
behavior; keep these instructions updated when contracts or commands change.

## Goals and scope

Follow [project priorities](docs/design.md#project-priorities) when choosing
tradeoffs. Tunix targets fast consumer desktop hardware, not mission-critical
or maximum-assurance deployments. Prioritize scalability, performance, practical
security with minimal overhead, and modern x86 extensions. Its mono/micro/exo
hybrid explores efficient isolated services using IOMMU, shared-memory IPC and
WAITPKG/MWAITX; UINTR/FRED are future experiments, not current guarantees.
Keep syscall-heavy VFS/filesystem/page-cache/block paths in kernelspace.

Do not silently add stronger persistence, hardening, copies or serialization at
substantial performance cost. Distinguish essential memory/lifetime correctness,
permissions and truthful API behavior from optional stronger guarantees. Use
Linux as the filesystem performance/semantics reference and measure overhead.
Existing conservative implementation limits are revisable contracts, not the
project's overarching priority. Ordinary ext2 data/metadata writes use Linux-style
buffering and explicit synchronization; preserve these documented semantics rather than restoring
per-edit durability by default.

- **Never assume a particular device, firmware or machine layout in core Tunix
  code.** Trace every hardware-dependent value from discovery through the
  kernel, SDK, services and applications. Keep specification constants in the
  backend that implements them. A quirk needs evidence of the deviation and
  the narrowest applicable match. If discovery cannot prove an assignment,
  preserve the current owner and report the missing evidence. For new shared
  interfaces, exercise a second, materially different layout or provider.
  QEMU defaults, one board's boot log and enumeration order establish no ABI.
  See the [display portability audit](docs/display-portability-audit.md).
- Design for many cores, processes, devices and bursts. Avoid arbitrary workload
  caps. Distinguish hardware/ABI constraints, accountable resource budgets,
  tunable defaults and scheduling quanta. Prefer demand-funded owner-local state,
  document remaining limits and test growth, pressure and reclamation. Before
  adding a capacity limit, check how Linux handles the same resource, including
  what the limit counts and what happens when it is reached. A fixed-size local
  array is not a protocol limit. Across the kernel, services and tools, follow
  Linux in using discovered sizes and demand allocation wherever it does so.
  Trace the size through consumers, including identifiers, observation ABIs
  and retirement; replacing only the producer array is insufficient. See
  [the capacity audit](docs/capacity-audit.md) before extending network queues,
  device registries or VM/VFS admission limits.
- Build a clean, scalable, fast UNIX-like hobby OS, mostly in freestanding C++20
  with x86_64 assembly for boot, interrupt entry, and context/state switching.
- Keep storage, memory and core process machinery in the kernel, with isolated
  userspace terminal and device services behind explicit hybrid boundaries.
- Require the common AMD Zen 3 / Intel Tiger Lake hardware feature baseline.
  Admission uses CPUID features, not CPU model names. Newer optional features,
  including AVX-512, must remain usable through capability checks.
- CPU-local EEVDF is the runtime default; retain FIFO for explicit experiments.
  The user has approved comparing bounded LLC peer assistance against shared-LLC
  EEVDF. Follow docs/scheduler-plan.md and docs/scheduler-comparison.md for the
  remaining work, accounting gates and pinned benchmarks.
- For interactive scheduler or terminal-owner changes, read docs/scheduler-interactive.md.
  Use known guest/host topology and sequential benchmark-interactive placements.
  Workload membership is process-wide and uses existing CPU timelines.
  Run test-process-info, test-userspace and the Geany compile replay after
  changing its launch, inheritance or accounting boundaries.
- Boot through BIOS or x86-64 UEFI GRUB using Multiboot2. BIOS uses raw sectors;
  the EFI image uses a FAT32 ESP read by firmware/GRUB. Tunix still needs no disk
  filesystem for normal boot. Opt-in kernel AHCI and writable FAT32/ext2 data
  filesystems are implemented; ext2 can also supply a persistent disk root.
- Demo boots through UEFI and prefers 1920×1080. UEFI_GFXPAYLOAD selects the
  GRUB mode list. Derive physical VT geometry from the accepted framebuffer;
  BIOS VGA, diagnostic paging, and PTY sizes have their own contracts.
- Keep visible VGA text or UEFI RGB framebuffer output as well as COM1 serial/debug output. The kernel prints
  `Hello world from tunix (x86_64 kernel)!` during boot.

Current functionality includes protected higher-half paging, physical/virtual
allocation, a heap, validated ACPI discovery, APIC interrupts and timers,
preemptible SMP kernel threads, waits/mutexes/joins, deferred work, and full
thread extended-state preservation. Ring-3 execution, private address spaces,
COW fork, clone, exec, exit/wait, basic POSIX-oriented signals, minimal libc/init,
and driver-thread IRQ notifications are implemented. The kernel VFS provides an
immutable embedded root, devfs and real open-file descriptions; PS/2 input feeds a terminal and
userspace typing demo. Copied channels, pipes, poll/select, socket pairs,
ext2 pathname Unix sockets and FIFOs, descriptor transfer, scoped services,
shared backing/rings and bounded POSIX/SysV IPC subsets are implemented.
Read docs/ipc.md for Unix socket lifetime and transfer contracts.

Run
`test-unix-sockets` and `test-unix-sockets-uefi` after pathname IPC changes.
Native BusyBox sh and its reviewed applets run by default with `make run`;
`BASH=1` selects Bash, and `BUSYBOX=0` or legacy `BASH=0` selects keytest. Read `docs/vfs.md` for backend/keyboard contracts. Read `docs/observation-compatibility.md`
before changing servicefs: its trusted backend has bounded immutable manifests,
per-open snapshots and mount retirement; the signed compatibility provider supplies
scoped userspace publication through the bounded broker.
Service RPC belongs in fallible open_unlocked preparation, outside topology/table
locks and before FD publication. Retained old directories cannot reconnect to a
replacement mount. Read `docs/userspace.md` for the
implemented subset and limits; do not claim full POSIX or Linux compatibility.

## GCC full LTO

Read docs/build-lto.md before changing link/compiler boundaries. USER_LTO and
KERNEL_LTO independently accept auto/0/1. Development/debug profiles default off;
demo sets LTO_DEFAULT=1, and PERF_TESTS=1 with SELF_TESTS=0/SCHED_DEBUG=0 defaults
on. Storage/shared-resize benchmarks also opt in without the general PERF_TESTS
payload. Explicit switches permit LTO qualification under self-tests and retain a
non-LTO comparison. Keep -g for symbols in either mode.
Kernel GPR C/C++ IR is resolved by GCC into kernel/lto.o with
-flinker-output=nolto-rel before raw final placement.

Audit this native object,
not source IR; check_gpr.py deliberately rejects unresolved LTO sections.
Keep generic cpu_policy.cpp, assembly and explicit SIMD/state test objects
outside that optimization domain. Userspace bootstrap, loader entry and IFUNC
memory primitives also retain native boundaries. Keep shared-library PIC,
CET/TLS/export properties, native-only linking and GCC-aware archives intact.
Run test-lto-toolchain, native userspace, required/AUTO/masked service profiles,
BIOS/UEFI shell/root and device regressions after changing these boundaries.
Performance comparisons need identical LTO settings and verified placement;
GNU Make jobserver coordination bounds simultaneous link workers.

## Development hosts (2026-10-29)

Development alternates between the Intel N100 and AMD Ryzen 9 9950X. Expect
either system at the start of a session; inspect CPU features, topology and
KVM access before selecting test backends or affinity. Neither host replaces
the other, and neither host's feature coverage substitutes for the other's.

The N100 Linux host addresses are `192.168.1.107` (Ethernet) and
`192.168.1.108` (Wi-Fi), verified 2026-11-09. The native Tunix network profile
uses `.107`. These are separate from the Linkr appliance endpoint; recheck
after DHCP changes.

The Intel N100 (Gracemont) has four cores, one LLC and no SMT,
with native PCID, INVPCID, WAITPKG and CET; MWAITX and AVX-512 are absent.
Use vCPUs 1/2 and helpers 0/3 on the N100.

The AMD Ryzen 9 9950X (Zen 5) has 16 cores/32 threads, two LLCs,
native MWAITX, INVPCID, AVX-512 and CET but no PCID in the validated profile.
Its same-LLC placement is vCPUs 1/2, split-LLC 1/9, SMT siblings 1/17,
and helpers 0,8,16,24. These CPU numbers apply only on the 9950X.

Use `-j32` for all builds on the 9950X, including validation profiles; reselect build parallelism on other hosts.
Use 24 vCPUs and 24 Make jobs for compiling projects inside Tunix on the 9950X.
Run directly on the host. Performance VMs use two vCPUs and run sequentially,
without concurrent builds or stress. Recheck topology when switching systems.
Preserve affinity reports. Pinning prevents migration, not unrelated host work.
Functional coverage may use more CPUs; that is not performance evidence.

Maintain `qemu/` on the fork's `tunix_dev_patches` branch, based on v11.1.2.
Validate and publish the referenced fork commit before updating the superproject
gitlink. Preserve existing patches and never track an untested moving tip.
Native MWAITX exposure requires host support, KVM's MWAIT exit-disable capability,
`cpu-pm=on` and `migratable=off`; migration is blocked even with invtsc masked.
`make test-qemu-mwaitx` checks exposure/refusal; `make test-mwaitx` checks actual
CPL3 timing, monitored stores and VM-exit behavior. CPUID alone is insufficient.

Architecture changes require explicit service hardware execution alongside
AUTO and masked fallback. Use `make -j32 test-service-execution` on the 9950X (select host-appropriate
parallelism on the N100), with
`SERVICE_TEST_WAIT=waitpkg USER_TEST_CPU_PM=0` on the N100 or
`SERVICE_TEST_WAIT=mwaitx USER_TEST_CPU_PM=1` on the 9950X.
Keep two guest CPUs: one-CPU guests park.
Required-backend service runs must pass common-TSC/CPL3 qualification and record
actual hardware-helper attempts with no PAUSE fallback. Benchmarks require native
wait qualification and verified affinity where the fixture pins vCPUs. Calls in
explicit hardware wait samples must exercise the selected backend. Benchmarks
default to the same host-derived hardware
profile as normal launches. Use `SERVICE_BENCH_HELPER_CPUS=0,3` on the N100
and `SERVICE_BENCH_HELPER_CPUS=0,8,16,24` on the 9950X.
See `docs/intel-validation.md`, `docs/amd-validation.md` and
`docs/synchronization.md` for qualification and limits.
Before physical N100 bring-up, read `docs/n100-hardware.md`: the board survey
and parser replays identify boot/admission gaps not covered by KVM qualification.
The diagnostic PID 1 includes bounded WAITPKG deadline/OS-cap/store-wake probes;
normal boots do not run them. `test-iommu-survey` checks the read-only VT-d register
snapshot and `test-iommu-scope` checks observational RMRR/alias reporting while
retaining activation refusals. Follow docs/n100-handoff-work.md for pending
physical handoff work. Transcribe/verify Linkr captures, then delete the images
and obsolete transfer staging as requested by the user.
`make -j32 diagnostic-uefi` builds the separate `build/diagnostic` profile with a
signed, noninteractive diagnostic init, full ACPI/PCI discovery and normal
IOMMU admission, without test/lab/storage startup. `test-diagnostic-uefi` checks
OVMF/KVM completion on two vCPUs. See `docs/diagnostic-uefi.md` for the selected
one-time Linux GRUB deployment using the ESP or `TUNIX` ext2 partition; targets
only build/test artifacts and never install a boot entry. The N100/Linkr setup
has no usable serial debug channel. Diagnostic builds retain a bounded RAM log,
replay early messages after GOP mapping, and reserve five display rows for fatal
output independent of interrupted writers. `test-diagnostic-log` covers capture
under sanitizers; `test-diagnostic-screen` and `test-diagnostic-fatal-screen`
qualify actual pixels without a serial device, including a real injected NMI.
Run VM tests sequentially. Diagnostic boot replays a fixed transcript snapshot
in numbered three-second pages after a ten-second init interval. Each cycle starts with a five-second hardware overview from published boot
data, distinguishing feature advertisement from active state. Use `tools/linkr_record.py` for bounded timestamped JPEG recording with the
Linkr skill/environment credentials; it sends no control input. Physical
deployment remains a separate stage; AMD MWAITX tests do not qualify N100 WAITPKG.
The native N100 report in docs/n100-hardware.md records qualified common-TSC,
WAITPKG timing/store-wake, two active VT-d units, restricted firmware display,
and protected xHCI diagnostic keyboard report/slot retirement. Persistent USB
service/shell qualification is tracked separately there. These board-specific
results do not qualify general physical assignment. The NVMe sections record
bounded native ext2 writes, clean reboot and 4-GiB persistence verification with
the current cache/driver configuration.

## Thread affinity

Ordinary kernel PS/2/AHCI/xHCI/NVMe, ACPI work, log, retirement and device/IOMMU
fault workers are migratable. Keep only CPU-local deferred consumers and the
qualified entropy collector pinned. Temporary boot/IRQ/power control uses BSP
scopes; do not broaden those scopes over DMA waits or filesystem work. Read
`docs/thread-affinity.md` for mask override and fault-epoch contracts. Diagnostic
`WORKER_MIGRATION_TEST=1` forces affected workers through timeout/CPU handoff;
production builds leave it zero.

Ordinary services/drivers retain scheduler-managed placement; do not pin each
service or worker to a core. Logical owners and SPSC endpoints identify threads,
not CPUs, and must tolerate migration. Fixed NIC/network affinity belongs only to
the explicit `NETWORK_BENCHMARK=1` fixture. Diagnose scheduling problems in the
scheduler rather than assigning permanent per-service cores.

Read docs/thread-affinity.md before changing placement authority. The native
TU_THREAD_AFFINITY API and pthread wrappers currently address only same-process
threads using complete task identities and pinned registry leases. A process's
immutable CPU ceiling is separate from thread affinity; fork/clone inherit the
creator mask and exec retains it. Clock-reference identity is not mutation
authority. SET has no copyout after mutation. Future taskset policy is same-UID
process management and root access to any process, with confinement/ceiling rules
and credential-transition semantics still to be specified. Run test-userspace
and required/AUTO/masked service profiles after scheduler/affinity changes.

## Desktop workload scheduling

Read docs/desktop-performance-plan.md for P-stage experiments.
CPU-local EEVDF accounts runnable workload groups by default.
Use `SCHED_WORKLOAD_GROUPS=0` for the flat control. Run test-fair-hierarchy and
benchmark-workload-fairness; compare Geany against the same 32-object
build at 1, 8 and 32 jobs. Dependency diagnostics only justify a new
handoff if they identify the blocked caller, exact runnable worker and
request retirement together. Keep shared IPC steady paths free of
per-request kernel bookkeeping.

## Process observation

Read docs/process-observation.md before changing process queries or accounting.
The native v1/v2 queries use bounded process pins and per-CPU publications.
V2 adds user/kernel/IRQ/idle attribution and resident RAM, preserving v1 layouts.
V3 adds stable terminal identity, credential-restricted exec-time argv, creation
UTC and bounded task-state sampling; preserve v1/v2 sizes and explicit validity.
`ps` uses v3 POSIX-style selection/formatting; `top` retains v2 interval sampling.
Run `test-ps` and the production process-info tests after metadata/utility changes.
The separate native usage query backs libc getrusage/times/clock and self process/
thread CPU clocks. Contended process samples use owning-CPU RPC outside locks;
current-thread reads mask interrupts. Final child usage transfers exactly once
with successful registry removal under the relationship lock. Preserve failed
copyout, automatic-collection and reparenting semantics. test-libc-usage covers
production libc conversion/error boundaries; test-process-info covers live POSIX
accounting.

Scheduler self-tests force the sampling RPC on every online CPU.
CPU-clock lookup uses a demand-allocated process-bound weak-reference index,
copied on fork and retained by exec. Tokens never wrap/reuse; task references include
the kernel thread incarnation, not only TID slot generation. Permissions are
rechecked on reads. Remote sampling pins placement only after observing on-stack
ownership, then drops locks before RPC. test-clock-references covers cache/floor/
capacity policy; production tests cover stale IDs, exec rekey and authority.
Mode writers require IF clear and cannot run from NMI/MC/DF. Device providers must
explicitly classify borrowed DMA RAM; cache type does not identify resident RAM.
Do not relabel v1 scheduled time as user/system time or mapped backing as RSS.
Run test-process-info and test-process-info-uefi sequentially for production
coverage and make test for publication/index
coverage, plus the required service-execution profiles for scheduler changes.

## Fast clocks

Read `docs/fast-clock.md` before changing clocksource publication or libc clocks.
The kernel-owned readonly auxv page shares canonical per-CPU floors, with thread
floors carried through scheduler accounting on migration. Preserve bounded
RDTSCP/floor/RDTSCP reads, checked result copies and syscall fallback for missing
or unqualified sources. `kern.fast_clock` cannot override qualification. Run
`test-clock-page`, normal and `FORCE_REFERENCE_CLOCK=1` userspace tests, and
required/AUTO/masked service profiles after clock or mapping changes.
Absolute realtime parks share the clock-step traversal in kernel/proc/realtime_wait.cpp.
Keep monotonic waits out of that registry. The userspace suite checks that
backward and forward steps affect armed realtime sleeps and futex waits.

## Power control

Read docs/power.md before extending reboot/shutdown or writable-mount retirement.
Root-only commands submit an orderly transition to PID 1. Keep daemon stop,
user TERM/KILL, service and driver retirement, and final storage/ACPI phases in
that order. Failures after filesystem clean-state commit must retain frozen backing.
Run test-power, test-power-uefi, test-power-unsupported and test-power-root[-uefi]
sequentially. Existing ext2 roots can use the commands under /recovery/bin.
Native N100 FADT reset and S5 power-off passed via the USB shell; see
docs/n100-hardware.md. The November 7 N100 storage run verified a synchronized
4-GiB file after clean reboot; this does not qualify sudden physical power loss.

## Hardware survey USB

Put device and firmware quirks in the subsystem that implements the relevant protocol.
Select drivers by standard interfaces or supported device IDs. Discover bus addresses,
resources, capabilities, DMA scopes and boot media at runtime. A platform fixup
requires evidence of a protocol deviation and the narrowest justified match.
Keep board measurements and qualification records in docs. Adding a machine should
never require adding a per-system source directory.

Read docs/hardware-survey-usb.md. The independent image boots a Linux initramfs
and signed Tunix survey init. Both check the image's PARTUUID and per-volume marker
before writing reports, and qualify the refusal with unchanged image bytes.
The Linux build uses a matching local kernel/module tree. Use a built-in serial
console for test-hardware-survey-usb. The AMD survey preflights IVRS units,
special interrupt sources and PCI requesters before retiring firmware controllers.
Preserve read-only refusal and result-volume identity checks. A native 9950X
survey report persisted to USB ext2 and passed all checksums when read from Linux.
See docs/hardware-survey-usb.md for this result and its input coverage.

The production `live-usb` target is separate from the survey. It boots normal
init with the demo userland on a writable ext2 partition and selects that
partition by GPT PARTUUID. Keep the EFI partition and root identities stable
when growing the root offline. Run `test-live-usb` to check a resize before
first boot, USB login, persistence and clean power-off with no internal disk.

## Display drivers

Read docs/display-contract.md and docs/display-driver-plan.md before changing
scanout ownership. Run test-display-portability for the independent SDK wire fixture
(nonzero pixel offset, padded rows, sparse outputs, equal-size timings and delayed
source consumption). Run test-display-multiple-uefi with QEMU_VIRGL=1 under
both IOMMUs for reversed PCI order, scoped render lookup and VT failover to a
different GPU and screen size. Use `test-wayland-login DISPLAY_TEST_SECOND_GPU=1`
for display policy candidate delegation and graphical login. Qualify buffer reuse
with `test-tvvt-native DISPLAY_TEST_RETAIN_FRONT=1 TVVT_NATIVE_RENDERER=pixman
TVVT_NATIVE_PANEL=waybar`. This fixture uses padded rows and releases each
source only after displacement. Run with both virtual IOMMU vendors.
For the native Intel combo HDMI/DVI backend, see [IG4 timing selection](docs/intel-display-reference.md#ig4-native-timing-selection).
Run `test-intel-modes` for VBT routing, timing and clock/watermark admission.
Use `displayctl modes` and `displayctl set-mode INDEX` on an N100 diagnostic
boot. Verify visible pixels at a non-16:9 timing, an invalid request, restoration
to GOP, and HDMI unplug/replug while a live console owns the output.
Run test-virtio-gpu-production and test-virtio-gpu-guest
sequentially with each virtual IOMMU vendor. The production-driver test checks
the advertised mode on screen. The self-test adds resize and restart coverage.
Keep firmware output visible through discovery and resource preparation.
For two simultaneous renderers, see the optional VT-d VFIO-user fixture in
`tests/display/README.md`.
For application rendering, read the offscreen section in docs/display-contract.md.
Use QEMU_VIRGL=1 for both GPU test targets and both IOMMU vendors.
Run test-mesa-egl for packaged Mesa, internal VirGL command validation,
EGL export, real scanout pixels and shell restoration. Test the software profile
with MESA_TEST_VIRGL=0. The optional MESA_VIRGL=1 driver profile admits the
reviewed stream, independently of the typed R2 renderer. Keep the winsys and
driver resource tables in sync before exposing additional adapters or commands.
For the native text console, run test-terminal-raster, test-terminal-screen
and test-terminal-gpu. With a populated AHCI demo root, test-terminal-gpu-apps
uses a disposable snapshot for Vim and htop. See docs/terminal-screen.md for
the launch and resize contracts. QEMU_GPU=0 selects firmware output in demo.
Use benchmark-wayland-interactive for isolated key-to-RFB-pixel measurements.
WAYLAND_LATENCY_TRACE=1 collects guest input, client, compositor and driver
intervals. Run the Linux/Weston reference sequentially at the same active
mode. The graphics render plan documents the frontend control and raw results.
Use benchmark-wayland-w9 for the production wlroots desktop under CPU, storage
and VirGL load. Keep raw times and worker progress together. Guest driver reply
and host RFB observations use separate clocks and neither measures panel scanout.
Use benchmark-wayland-keys to measure PS/2 IRQ-handler entry to the client
callback. Pair Tunix and Linux with matching seeds and scan set 2. Never pool
older post-read results with IRQ-entry samples. TVVT_W9_TRACE=1 splits the
keyboard path at compositor dispatch without a client redraw.
Use `benchmark-tvvt-interactive` for the full TVVT and Waybar desktop with
idle and CPU-loaded GUI and terminal cases. Run Pixman and
`TVVT_NATIVE_RENDERER=egl` sequentially. Keep the fixed-cadence host listener
and verify affinity at both measurement boundaries. See docs/tvvt.md.

The optional Wayland ports use Pixman or VirGL composition, a private
session runtime directory and one output. Read
docs/graphics-render-plan.md before changing the wire, buffer or output path.
Run test-wayland-wire, test-wayland-scene and test-wayland-output for wire,
software composition and 2D scanout. Run test-wayland-seat and test-wayland-egl
sequentially on both virtual IOMMUs for input, output switching, mixed EGL/SHM
and restart. Keep seat and display grants scoped to the nominated image and
provider. Preserve checked SHM copies and the immutable render-allocation
contract when changing buffer release or scanout. Run test-wayland-login for
physical foreground login admission, background refusal and graphical logout.
Keep the login session as the parent of its compositor. Signed display-srv
redeems the exact-image invitation and handles transitions outside the
steady-state frame and input paths.

Use `test-wayland-login` for production compositor and display policy crash
recovery, including a policy restart with graphics suspended. Run
`test-wlroots` for the native Pixman/headless and nested outputs and client SHM
fault handling. Run `test-wayland-w8` sequentially with both IOMMU vendors for
nested resize, GLFW VirGL and keyboard repeat, and physical output metadata.
The cross builds need host CMake, Meson, Ninja and the Wayland 1.25 scanner
on PATH.

Run `test-wayland-greeter` for graphical first-boot setup, password verification,
logout and return to text login. The private dialog belongs to init’s login worker.

For a graphical login, `startwayland` launches the wlroots desktop with
`tvvt` as the background and Waybar on top when the packages are installed.
`startwayland --terminal-only` keeps the standalone terminal. Read docs/tvvt.md.
Keep prelogin rendering in the separate greeter and reuse the userspace VT
parser. Run test-wayland-greeter under both virtual IOMMU vendors and add
TVVT_TEST_APPS=1 for the Vim mouse and htop Setup checks.

Use `test-tvvt-desktop` for the separate wlroots nested desktop. It qualifies
TVVT's two-buffer Wayland path, private terminal and layer-shell bindings,
stacking focus, fullscreen, the packaged cursor and clean scene retirement.
Run `test-tvvt-native TVVT_NATIVE_PANEL=waybar` with native Pixman and
`TVVT_NATIVE_RENDERER=egl` under both virtual IOMMUs. It checks taskbar actions,
panel restart, VT transitions and compositor death at the physical guest seat.
The Waybar profile also exercises Appearance's live panel theme, window frames
and terminal PTY size. Use `TVVT_NATIVE_PANEL=gtk` for the GTK layer-shell probe.

Native desktop presentation runs on a worker after the Wayland thread composes
and flushes. Keep the buffer and lease through driver retirement, and return
to the Wayland loop for callbacks and pacing. Run the P4/P5 glmark2, Geany
and delayed two-window comparisons using `TVVT_SYNC_PRESENT=1` as the
synchronous control. See [desktop interactivity](docs/desktop-performance-plan.md)
for commands and endpoints.

## USB input and storage

Read docs/usb.md for the BOT contract. Storage uses the kernel block ledger,
64-KiB aligned controller DMA and non-DMA request staging. Keep disconnect
separate from successful DMA retirement and never retarget old block identities.
Run test-usb-storage-uefi with both virtual IOMMU vendors and USB_TEST_HIGH_SPEED=1
after transfer or root-admission changes. The fixture boots from a GPT USB image,
checks clean ext2 persistence from Linux and verifies unplug/replug while USB
input stays live. Physical xHCI enrollment still follows the reviewed platform
handoff policy.

Read docs/usb.md before extending USB transport, HID interpretation or input
service authority. The demo enables USB_BOOT and attaches an absolute USB
tablet. Use `QEMU_USB_POINTER=usb-mouse` for relative motion tests.
Q35 and the reviewed N100 network profile support independently
admitted NIC and USB domains. Kernel xHCI workers retain DMA/IRQ ownership; hard IRQ only acknowledges
and wakes. Unknown completion or uncertain retirement retains controller backing.
The signed input role (ID 5) receives copied reports and bounded Output requests,
with no MMIO/DMA grants. It implements HID decoding, US layout, repeat and USB LEDs.

PS/2 snapshots join the same path when enabled. The private three-page input/terminal
ring has process-bound mappings, inert fork inheritance and coordinated peer closure;
ordinary apps still use terminal descriptors and cannot subscribe to raw input.
Run test-usb-runtime[-uefi], test-usb-keyboard[-uefi] and test-usb-shell[-uefi]
sequentially with IOMMU_TEST_VENDOR=intel and amd. USB_TEST_HUB=1 exercises hubs;
USB_TEST_PS2=1 adds mixed-path coverage to runtime tests. Host USB/HID policy tests
are in make test. usb-hardware-uefi builds an isolated exact-board N100 payload;
it does not install or change boot entries. Native screenshots must be transcribed,
visually checked and deleted after retaining concise evidence.

## Collaboration and execution

- For substantial changes, present the intended changes before implementation.
  Ask about unresolved architectural choices; resolve routine implementation
  details using existing contracts and the user's instructions.
- Run commands directly on the host from the repository directory. The user
  explicitly prefers this over Docker or a command sandbox. Follow the active
  tool permissions when host execution requires a special invocation; do not
  claim that the tool sandbox can be globally disabled by an agent.
- Check host access to `/dev/kvm` before declaring KVM unavailable. A tool
  sandbox can hide that device or supplementary groups even when the user's
  terminal can run KVM. Report that distinction accurately.
- Preserve unrelated worktree changes. Inspect `git status` before editing or
  committing and stage only the intended work. Do not commit or push merely
  because implementation is complete; follow the user's requested scope.
- Keep changes readable, document material limits, and distinguish functional
  emulator results from hardware performance measurements.

## Mount namespace work

The common libc dispatch implementation and authority audit are complete; their
contracts live in `docs/service-dispatch.md` and `docs/service-authority-audit.md`.
Follow `docs/service-notifications-plan.md` for approved notification, dependency
and optional adapter-lifetime work. Preserve separate trust boundaries and keep
hardware acceleration capability-gated. No networking or service-injected code.
Read `docs/service-events.md` before changing combined event waits. V1 keeps
one shared predicate; V2 pins up to eight independent words. V3 pins up to 128
with request-sized backing and a separate ready-word bitmap. They share
the ordinary futex FIFO/count semantics and poll readiness, pin shared backing
by object/offset, and release subscriptions before stack/key/FD reclamation.
The internal SharedEvent helper requires one consumer and cooperating producers;
it is not an aggregate trusted across hostile providers. Run test-userspace and
required/AUTO/masked service profiles after wait changes; require the event marker
and actual helper hardware attempts for required profiles.

The reference dispatcher defaults to a private shared completion event (one
page/object charged to existing quotas); Config::shared_completion_event=false
explicitly selects the pipe backend. Capture before scanning, join all producers
before unmapping, and preserve absolute setup deadlines. Clients never receive
this aggregate. Its combined-wait count is separate from libc futex park counts.
Read `docs/service-dependencies.md` before changing dependent execution. An
exclusive preconnected client and declared acyclic path enable eight bounded
dispatcher continuations; workers never claim those transforms. Path metadata
does not grant authority or attest arbitrary peer dependency graphs. Only a
definitive unpublished EAGAIN permits requeue; loss closes affected upstream
connections with unknown outcomes. Copy results before RELEASE, retain executing
ledger backing until local retirement, and abandon dependencies before worker
joins on shutdown. Run host state tests, live wait profiles and the production
service demo's two-service chain after lifecycle changes.

Follow `docs/mount-namespaces.md`. Approved scope: all threads in a Process
share its filesystem view; switching requires exactly one kernel-visible thread
and must serialize with thread creation/retirement (including libc helpers).
Implement shared/slave propagation and scoped capability delegation. Do not fall
back to private-only propagation or independent per-thread views without review.
Keep filesystem contexts independently reference counted so a future Linux
compatibility path can use per-thread references without redesigning topology.
That extension is not implemented; reject unsupported thread-local operations
rather than silently changing the process-wide view. Process now owns a separate
root/cwd/umask context; fork snapshots it, threads share it and exec retains it.
MountTopology indexes demand-allocated attachments under `fs.mount-max`; scoped resolver/
getcwd helpers preserve view identity and stop detached-root escape. Edits require
NamespaceWrite, walks NamespaceRead; drop transferred publication pins after
unlocking and empty tables before destruction. Shared dentry cover counts protect
mountpoints across views. Normal boot imports root/devfs/recovery and selected
storage attachments into a permanent boot namespace before starting processes.
Process VFS/exec operations carry their selected namespace explicitly; legacy
publication remains for boot construction and kernel fixtures. TU_NAMESPACE
provides descriptor-backed inspect/copy/join rights, attenuated handles and
single-task process entry; no mount-management rights are implied. Trusted
shared/slave propagation is implemented. Preserve attachment identity,
retained directory-FD semantics and iterative reclamation of detached ancestry.
MountNamespace owns a local topology lock and nonrecycled identities. Namespace
and view allocations charge the kernel metadata byte budget. A namespace also
charges the creator's effective UID under `user.max_mnt_namespaces`; handle transfer
does not move the charge. Clone snapshots pins,
allocates outside topology locks and revalidates the source revision before
commit; remap root/cwd by view identity, never path strings. Global ancestry
exclusion still precedes local topology locking. Final release drains under
exclusion and drops backing pins afterward, in sleepable context. The namespace
self-tests cover retained growth, partial-preparation OOM and concurrent-edit
EAGAIN. Propagation plans pin every destination, allocate before commit and
revalidate revisions under namespace locks ordered by identity. Group records
charge the kernel metadata budget. Prepare new records before commit and free
retired records after dropping publication exclusion. Shared-slave events flow
downstream only. Slave groups retain their upstream groups and group IDs never
recycle.
Run test-mount-propagation plus live userspace tests after graph/event changes.
Normal process/boot traversal uses scoped attachments. Preserve additive
readonly/nosuid/noexec/nodev policies in clones, image snapshots, descriptor
operations and future propagation. A readonly devfs still permits device-content
writes unless nodev rejects the open. Backend enumeration supplies names/cookies;
the VFS resolves visible inode identity in the descriptor's original published
attachment tree. Foreign FDs retain that tree; detached roots never reconnect.
Scoped walks release global admission before backend lookup/I/O. NamespaceRead
must receive the base/foreign descriptor paths as well as the selected namespace;
it pins up to three original trees, locks them by identity and acquires backing
ancestry leases by address. Never reacquire global admission from a backend while
holding these local leases. NamespaceWrite retains global publication admission
and exclusive backing ancestry for mutation; legacy/raw-table fixtures keep the
global fallback. Drop local locks before namespace pins. test-userspace checks
peer publication during a paused walk and shared-backing rename exclusion.

Namespace entry takes the process image gate and requires exactly one actual
kernel task. Libc retires its hidden reaper; it never stops application siblings.
Handles are mandatory CLOEXEC; membership survives exec. Fork shares membership;
CLONE_NEWNS copies attachment identity and propagation relationships. Explicit
TU_NS_ISOLATE leaves all peer/master groups in the copy. Preserve handle and outer
FD attenuation through derivation/SCM_RIGHTS. Confined processes cannot create or
enter a view to recover pathname authority. Signed role contexts cannot switch.
Run the live namespace tests through test-userspace after API/context changes,
plus full host, service wait profiles and ext2-root regression coverage.

Servicefs scoped publication forces all four restrictive attachment policies and
forbids submounts. Provider retirement removes all nonroot attachments of that
backing, including private namespace clones, using detached records as batch links
and ordered local writers. Completed snapshots survive and stale directories never retarget.
Do not replace this with detaching only the original namespace's attachment.

## Service-backed libc dispatch

Read `docs/service-dispatch.md` and `docs/service-authority-audit.md` before
changing dispatch or binding lifetime. The common libc cache routes only built-in
adapters; fallback requires proof of no submitted effects. Common kernel binding
pools own protected mapping/FD/space lifetimes; backend policies retain authority
and wire protocols. VFS and process changes call the common registry. F_SETFL
holds the owning policy gate through flag publication. Socket offers are always
nonblocking and retain their bindings with updated flag mirrors; terminal and
stream policies still withdraw before publication.
Pin/classify the immutable file before taking the provider gate; a worker's
unrelated I/O must not wait for its own attachment RPC. Detach must report whether
the worker dropped pointers: uncertain server VAs stay inert and never recycle.
The generic enrollment API and legacy terminal API use the same binding.

The bootstrap binding matrix sweeps production enrollment allocation failures,
checks exact reference/page recovery and retires with allocation disabled. Keep
its failpoints under SELF_TESTS and before any userspace task starts; test-userspace
and test-service-execution require its completion marker.
Image authentication establishes launch identity, not continuous code integrity:
active-role dlopen refusal is libc policy; native VM still allows anonymous
executable mappings under W^X. Privileged operations must always enforce kernel
role/grant ceilings independently of which code a service executes.
For administrator-approved disk executables, read docs/capability-profiles.md.
Keep profile grants separate from signed roles. Changes to profile launch, executable
mappings, remote authentication or package reconciliation require the native
test-tpkg-tools and test-tpkg-tools-uefi suites, test-tpkg-fences and test-user-auth.
Read docs/openssh.md for the runit-managed daemon, profile enrollment and login
handoff. Run test-openssh and test-openssh-uefi after changes to that handoff.
Use benchmark-openssh for 256 MiB SSH and plain TCP comparisons on pinned QEMU vCPUs.

Signed roles are init=1, EDU=2, NIC=3, terminal=4, input=5, compatibility=6
stream=7, network=8, users=9, storage=10 and GPU=11. The network bootstrap receives process/image-bound NIC
scopes through START_NETWORK, never device grants. Read docs/nic.md and docs/nic-notifications.md before changing
its delegated-peer attestation, mandatory CLOEXEC or fork refusal. Queue CREATE/
ATTACH binds six disjoint components in two kernel-created objects with immutable per-peer mapping ceilings;
shared backing pins outlive peer loss. DELEGATE_NIC requires init-to-network image
lock ordering and explicit notification, never silent retargeting. Run the host
NIC transport tests and test-nic-multi[-uefi] on both IOMMUs, with and without
NIC_TEST_MULTI_UNIT=1. NIC data workers allocate nothing and continue accepting
scan hints while DRAIN waits for CQ consumption. Normal boot starts network-srv
with the admitted NICs, or loopback when none are available; test-nic-multi[-uefi]
covers multiple delegated devices and replacement.
The opt-in stream fixture uses the existing controlled provider
and scoped connection-directory factory. Run test-service-stream[-uefi] for its
shared/copied, transfer, confinement, crash/restart and delayed-pointer tests.
Service mappings also back USB input; preserve inert fork inheritance and the
RAM-derived service mapping page budgets. Run host dispatch tests, live userspace/keyboard tests,
USB shell, ext2 root and required/AUTO/masked service execution after changes.

## Internet sockets

Read `docs/network-udp.md`, `docs/network-tcp.md`, `docs/network-direct.md` and
`docs/network-internet.md` before changing the
network socket broker or packet owners. The process-wide default network context
is a weak exact provider incarnation selected through a connection capability.
Fork/exec inherit it; controlled service launch starts empty. Context changes
require one actual kernel task under the image gate, and capability mode forbids
new selection. Existing descriptions never retarget a replacement provider.
Kernel FD rights and credential stamps remain authoritative; UID alone is not
provider authority. Per-description RPC leases must not span readiness waits.
Keep CREATE, receive and SO_ERROR offers transactional across failed copyout;
order independent readiness and replies with the same owner sequence. Final descriptor/transfer-owner
release queues prepaid retirement and retains its quota until ACK or role loss.
Socket and NIC state are owner-confined; cross-owner lanes have one producer and
one consumer, and only immutable packet pins/value identities cross them.
Run `test-network-udp`, `test-network-udp-server`, `test-network-udp-peer`,
`test-network-udp-tsan`, native userspace and sequential `test-nic-multi[-uefi]`
with both IOMMU vendors and `NIC_TEST_MULTI_UNIT=1`. Process/libc context changes
also require required/AUTO/masked service execution. TCP uses prepaid owner-confined
connections and a bounded SYN cache; only cumulative ACKs reclaim transmit bytes.
NIC completion and SACK hints cannot free retransmission storage. Service endpoint
IDs encode owner placement independently of kernel cookies. Accept reserves a
child through address copyout and FD publication; cancellation restores the queue.
Final descriptor/transfer-owner release must unblock accept/connect waiters even while they retain
file pins. Protocol orphans remain charged until safe closing/TIME_WAIT retirement.
Run `test-network-tcp`, `test-network-tcp-connection`, `test-network-tcp-server`,
`test-network-tcp-peer`, `test-network-tcp-linux` and `test-network-tcp-freebsd`
after TCP changes, plus the eight-profile NIC matrix. Read `docs/tcp-ack.md`
for owner-confined delayed ACK/window policies and runtime controls; substantial
window reopening must override a pending delay to avoid sender stalls. The Linux peer uses a private
user/network namespace; the FreeBSD peer uses a checksum-pinned disposable image.
Direct sockets reuse common process-bound mappings with a kernel-published socket
kind. Owner workers snapshot hostile requests, stamp trusted endpoint/cookie IDs,
and bound each batch to four chunks. Direct read offers commit only after payload
and metadata copyout; expiry/detach consumes exposed non-peek bytes. Unknown sends
never replay. Large UDP sends and receive buffers remain mediated to preserve
atomicity/truncation. Provider shutdown must unbind after joining workers and before
freeing mapping ledgers. Keep disconnected provider slots claimed until actual
role retirement. Read leases permit opposite-direction writes; copied controls
wait for a newer owner sequence only after an explicit no-effect rejection.
Run test-network-direct and the direct live marker on both
service lifetimes. Refresh owner clocks before assigning packet/read-lease deadlines.
Shared network orchestration lives in `userspace/services/network/runtime/service.hpp`;
keep new protocol logic in its own modules. Cross-owner callbacks share one total
turn budget with rotating source/class selection. Preserve timer checkpoints,
separate command/NIC/direct progress and rescan-on-budget-exhaustion semantics.
`net.work.*` controls and optional `/etc/network/network-srv.conf` are documented in
runtime-tuning.md. `sysctl -p` preflights the whole file but applies writes in order;
a later failure may leave a prefix applied and must not trigger blind replay.
Run test-network-work-schedule, test-network-tuning-tool, test-network-direct,
the live one-item NIC matrix and required/AUTO/masked service profiles after changes.
DNS wire/transaction/answer/cache/pending foundations live under `network/resolver/`; read docs/network-dns.md
before extending them. Native asynchronous lookup FDs and scoped static policy
are integrated, along with libc hostname/PTR lookup, caller-namespace hosts/services
and native boot-file/tool policy. Per-link routing/search and DHCPv4/v6/RA learned
policy are integrated. Static matched scopes retain precedence over learned scopes. Matched-scope failure never falls through to general
DNS. Freeze candidates/upstreams/view and one deadline across search steps; stage
continuations after callbacks return and never cache under an unexpanded alias.
Route publication advances DNS cache views; scoped servers bind sources from
their exact admitted attachment. Coupled A/AAAA shares one candidate and scope;
advance only on two negative answers and reject conflicting positive canonical
names.

Require the live scope and coupled markers in the NIC matrix.
IPv6 contracts live in docs/network-ipv6.md. One link control owner handles
DAD/RA/SLAAC/DHCPv6/MLD; each negotiated queue owns private neighbor, reassembly,
PMTU and output state, refreshed from value-only configuration snapshots. IPv6
UDP/TCP share the family-parameterized socket engines, with kinds 5/6 and scoped
24-byte addresses; preserve existing IPv4 layouts and direct page offsets.
IPV6_V6ONLY is fixed true; mapped endpoints and forwarding are unsupported.
The November 11 N100 run qualifies real-LAN SLAAC/RA DNS and physical UDP/TCP,
plus DUID-restricted DHCPv6 acquisition/rebind/release/expiry and persisted IPv6
downloads; read docs/n100-hardware.md before extending physical claims.
Run test-network-ipv6, test-network-dhcp6, test-network-ipv6-sockets, native userspace,
Linux/FreeBSD TCP peers, HTTP IPv6 root tests, NIC/IOMMU and multiqueue matrices,
and required/AUTO/masked service profiles. benchmark-network accepts
NETWORK_BENCH_FAMILY=4/6 with identical LTO/wait/placement gates.
DHCPv4 lives under `network/autoconf/`. Read docs/network-configuration.md.
Group zero owns each client and submits private frames through existing NIC
credits. The dispatcher composes static and lease contributions, fences TX,
and atomically publishes routes, DNS and the source family mask. Preserve
attachment epochs, exact bind withdrawal and pending offer lifetimes. Lease
deadlines use the first submitted REQUEST timestamp. Run test-network-dhcp4,
test-network-dhcp4-live[-uefi], test-network-dhcp4-expiry and test-userspace.
Preserve canonical wire-label identity, checked compression/record extents, borrowed
packet lifetimes and distinct unrelated/truncated/capacity outcomes. Run
`test-network-dns-wire`, `test-network-dns-transactions`, `test-network-dns-answers`,
`test-network-dns-pending`, `test-network-dns-sockets`, `test-network-dns-owner`,
`test-network-dns-service`, `test-network-dns-domains`, the independent host `test-network-dns-peer`, source audit and native userspace after resolver changes.
Transaction backends copy query bytes, reserve completion capacity, consume replies
before RX retirement and use value-only attempt keys. No synchronous self-RPC.
The native DNS socket adapter invokes owner-local engines directly, never libc
sockets/self-RPC. Only trusted calls select its internal cookie realm; no wire
field selects it. Intercept internal endpoint readiness before FD publication,
consume returned event views before the next poll/stop and retain TCP orphan
backing independently of adapter slot retirement. The resolver Owner coordinator
composes jobs/cache/pending state on a logical owner. Service request descriptors
reuse broker quotas and offers, with lookup starting only after CREATE ACK. DNS
policy replacement uses the scoped management FD and a distinct generation, not
the global route rendezvous. Require the live DNS marker in the NIC matrix;
lookup must remain usable in capability mode. Keep a single alias-chain deadline and fresh
wire identity for each followup; reset transactions and acknowledge producer
retirement only after callbacks return. Deferred answers age TTL from the original
completion timestamp. Run adapter/coordinator tests in host and native profiles.
Pending lookups preserve independent waiter deadlines and cancellation; queue
producer stops outside poll callbacks and retain group quotas until logical
producer retirement is acknowledged. This is not a DMA retirement fence.
Only owned semantic results enter the view/generation-keyed cache; keep SOA-backed
negative lifetimes, type-specific NODATA, alias-aware NXDOMAIN and absolute
cross-packet CNAME expiry. Cache-pressure misses never fail an otherwise valid lookup.
TCP receive storage uses owner-local prefunded 16-KiB chunks and one unpinned
refiller per service. Defaults are a 65535-byte initial target, 32-MiB autotuning ceiling,
FreeBSD-derived autosizing and a 64-MiB shared allocation budget. Preserve frozen
SYN policy/reservations, funded credit, highest advertised right edge, separate
actual-ACK history for PAWS, read offers and wrap-safe pointer-only growth/trim.
Explicit SO_RCVBUF disables autosizing and is inherited by accepted children;
minimum sizing must fit at least one selected scale quantum. Join owners, clear socket
and SYN reservations, close pools, then join refiller before destroying backing.
Read docs/network-tcp.md for controls, stats and fallback. Run host connection,
server, receive-pool/TSan and autotune targets, real OS peers, the eight-profile
NIC matrix and required/AUTO/masked execution after changes. Read
`docs/rtl8169.md` for physical scaled-window measurements.
Static fixture addressing
and functional KVM evidence do not qualify normal deployment or performance.

## Repository map

| Path | Responsibility |
| --- | --- |
| `Makefile`, `mk/` | Root targets; build configuration, kernel, images, QEMU, tests |
| `kernel/main.cpp` | Boot initialization order and self-test orchestration |
| `kernel/arch/x86_64/` | Boot/AP entry, CPU policy, descriptors, IRQ entry, APICs, clocks, paging, context and extended state |
| `kernel/include/kernel/` | Kernel interfaces and hardware/concurrency contracts |
| `kernel/mm/` | Boot memory map, sharded page allocation, frame caches, heap, safe scheduling checkpoints |
| `kernel/proc/` | Process ownership, EEVDF/FIFO schedulers, preemption, waits and synchronization |
| `kernel/irq/` | Timer queues and CPU-local deferred consumers |
| `kernel/firmware/` | ACPI parsing and platform discovery |
| `kernel/drivers/` | VGA/RGB display, COM1 serial, PS/2, AHCI, USB/xHCI and reusable handoff protocols |
| `kernel/block/` | Checked block requests, FIFO/lifetime policy and immutable device registry |
| `kernel/tty/` | Terminal authority, service broker and direct-mapping lifetime |
| `kernel/console.cpp`, `kernel/debug.cpp` | Scoped foreground colors, shared kernel formatter and serialized printf/log records |
| `kernel/tests/` | Boot self-tests and opt-in performance measurements |
| `kernel/sys/` | Syscall dispatch, checked user buffers, console descriptors |
| `kernel/fs/` | Kernel VFS, owning paths, embedded root/devfs, shared cache and file/descriptor ownership |
| `kernel/ipc/` | Bounded copied transports, UNIX stream/sequenced-packet pairs and readiness |
| `include/tunix/` | Shared process, signal and IRQ ABI |
| `userspace/` | Init/libc, native shell integration, signed services and tests |
| `tests/` | Host tests using production implementations or pure policy helpers |
| `tools/` | Raw disk builder, bounded QEMU smoke runner, instruction audit, cleanup |
| `docs/design.md` | Detailed architecture, ownership rules, limits and future work |

Generated files stay under `BUILD_DIR` (default `build`):
`kernel/tunix.elf`, `kernel/tunix.map`, and `images/tunix.img`.
Do not add generated objects, images, or logs to Git.

## Build, boot and debug

On Debian/Ubuntu, the baseline dependencies are:

```sh
sudo apt install build-essential binutils openssl grub-common grub-pc-bin python3 python3-venv \
  curl xz-utils ninja-build pkg-config libglib2.0-dev libpixman-1-dev libgtk-3-dev
git submodule update --init -- busybox
make qemu-build
make check-tools
make -j
make disk
make run
```

`make qemu-build` is a required setup step. `tools/build-qemu.sh` builds the
`qemu/` checkout with GTK/KVM/TCG support and no system install. Preserve the
maintained `tunix_dev_patches` checkout. Fresh setups initialize the
published commit pinned by the superproject; preserve existing local patches.
It defaults to eight build jobs (`QEMU_BUILD_JOBS` overrides this).
`make clean` with the default BUILD_DIR also deletes this tool; rebuild it afterward.

Native x86_64 GCC/binutils work without linking host libc or libstdc++.
`CROSS=x86_64-elf-` selects a cross toolchain; `HOST_CXX` independently controls
host tests. Only `ARCH=x86_64` is implemented. Override `GRUB_DIR` when the BIOS
GRUB modules are installed somewhere other than `/usr/lib/grub/i386-pc`.

`make run` (alias `make qemu`), `make run-headless`, and `make debug` default to
`-cpu host,migratable=off -accel kvm`. They intentionally do not silently fall back to TCG.
Interactive and benchmark targets default to `QEMU_WAIT=auto`, which selects
native AMD MWAITX with `cpu-pm=on` or WAITPKG with `cpu-pm=off`. Explicit
`mwaitx` and `waitpkg` profiles require the selected feature at QEMU startup.

Init reports its qualified libc backend and benchmarks reject unavailable
execution. Dedicated regression fixtures retain explicit CPU masking. Interactive
QEMU defaults to four CPUs
and 8192 MiB RAM; benchmark targets default to two CPUs. Use `QEMU_CPUS=4` for functional SMP and
`QEMU_MEMORY=16G` for additional high-memory coverage. Use at least 8 GiB for
representative guests; reserve smaller sizes for explicit pressure fixtures. Ctrl-a x exits terminal QEMU.

```sh
make run QEMU_CPUS=4
make run-headless QEMU_CPUS=4 # QEMU 11+ and CET-capable KVM required
make debug
gdb build/kernel/tunix.elf
# target remote :1234
# break kernel_main
# continue
```

The raw image defaults to 64 MiB (`DISK_SIZE_MB`). Sectors are 512 bytes; GRUB
boot code occupies LBA 0, core.img starts at LBA 1, and the kernel ELF starts at
LBA 2048. GRUB loads it through an embedded blocklist. Remaining bytes are unused.
There is no partition table or filesystem, and image creation needs no mount,
loop device, or installation of GRUB onto a host disk.

## Normal IOMMU boot

`IOMMU_BOOT=1` defaults on. Interactive BIOS/UEFI targets use Q35, split IRQ-chip
mode and `QEMU_IOMMU=auto` (AMD-Vi on AMD hosts, VT-d otherwise). Explicit
`amd`, `intel` and `none` profiles are available. `IOMMU_BOOT=0` disables normal
activation while preserving discovery; `QEMU_MACHINE=pc QEMU_IOMMU=none` selects
the older machine. The fw_cfg `opt/tunix/iommu=q35-isolated-v1` launch assertion
selects only the reviewed virtual platform, after KVM CPUID identification.
No physical provider is authorized; normal reviewed NIC grants follow the controlled
signed-service policy described below. Unsupported ownership
or missing launch proof refuses activation; selected takeover failures stop.
Normal runtime keeps requesters blocked, remaps keyboard/SCI, and retains protection
and backing on unexpected fault/overflow. Labs bypass normal activation and share
the Q35 handoff and IRQ-transition implementations. Read the normal-runtime section
in `docs/device-protection.md` before extending this policy.

Run `test-iommu-boot` and `test-iommu-boot-uefi` sequentially with
`IOMMU_TEST_VENDOR=amd` and `intel`. The runner also checks unmarked/hidden-KVM,
unknown ownership, disabled activation and injected fault profiles; retain serial
and command JSON. Include default `SELF_TESTS=1 SCHED_DEBUG=1` boots as well as
production coverage. `test-fw-cfg` is in `make test`. Boot-owned objects must use
constant initialization; the linker retains and rejects `.init_array` entries,
since tunix has no global-constructor runtime.

## Reference service demo

`/bin/service-demo [copied|shared|both]` is an embedded static PIE. `SERVICE_DEMO=1`
runs it before the normal shell/keytest launch; the default is zero. It launches a
confined frontend and leaf, each with two workers, plus independent copied/shared
clients. Transforms use the bounded dependency pipeline; counters stay local to
the frontend. It validates outputs, joins both services and verifies empty credits. Use
`make -j32 test-service-demo` and `test-service-demo-uefi` for SELF_TESTS=0,
SCHED_DEBUG=0, PERF_TESTS=0 execution on two vCPUs. Production uses libc AUTO;
explicit WAITPKG/MWAITX execution counters remain in `test-service-execution`.
The demo discards inherited descriptors 3..255 before creating its scope; this
bound follows kernel::vfs::max_descriptors and must change with that contract.
The service retains only write/stat diagnostic rights plus its protocol handles.

## Whole-service benchmark

`make -j32 benchmark-service` builds a separate SELF_TESTS=0/SCHED_DEBUG=0,
PERF_TESTS=1 image and runs exactly two vCPUs. Defaults pin vCPUs to 1/2 and
helpers to 0/3; `SERVICE_BENCH_VCPU_CPUS`, `SERVICE_BENCH_HELPER_CPUS` and
`SERVICE_BENCH_OUTPUT` override placement/output. Runs must remain sequential
without concurrent builds or stress. The runner requires common-TSC/CPL3
qualification, verified affinity and actual worker hardware attempts in each
required-backend sample.

WAITPKG is the N100 default and MWAITX is the 9950X
default. AUTO and the required backend are interleaved in one run. Preserve raw
serial, JSON, source/image hashes and affinity reports under BUILD_DIR. Read
docs/service-benchmark.md before interpreting latency, guest scheduled time,
transport counts or configured pool sizes. `test-service-benchmark-runner`
rejects incomplete/unqualified evidence and is part of `make test`.

## Service image identity

Core userspace subsystem executables end in `-srv`; device-specific driver
executables end in `-drv`. Central input handling is a subsystem service; a
future Xbox controller driver would be device-specific. Ordinary userland daemons
conventionally end in `d`, without strict enforcement. The executable and role inventory is in docs/service-identity.md. Keep build artifacts,
signed launch argv, recovery/root inventories and test expectations consistent.
Role IDs and IPC API names are independent of executable names. See the naming
section in docs/service-identity.md for persistent-root upgrade notes.

The accepted initial service authority is kernel-first: build-authenticated roles,
compiled permission profiles and controlled launch. A manager hierarchy is deferred.
Read docs/service-identity.md before changing image trust, role launch or granting
permissions. Image authentication covers embedded init, EDU, NIC and terminal
roles with Ed25519 over a versioned record and SHA-512 of the entire ELF.
Authentication alone grants no capabilities and leaves the
laboratory manager path intact. Ordinary unsigned applications remain supported.
Boot validates compiled role ceilings before identity publication.
Read `service_policy.hpp` for exact launch/device/endpoint eligibility and budgets;
controlled launch enforces instance slots and charges live device bundles.
Controlled launch uses exact verified static backing and fresh configured process
state. Init may start EDU, NIC and terminal services; ordinary exec/fork never
claims a role. Same-process
threads share it; cross-process CLONE_VM/CLONE_FILES from active roles is refused.
Hardware roles cannot fork, including before grants and after their CPU retirement.
Successful exec/exit revokes roles. Slots stay charged through actual process
destruction, including retained ancestry/zombies. Device grants keep a separate process
pin and resource charge until the final grant object is reclaimed, even after CPU
detachment or throughout quarantine. START_DEVICE selects a reviewed free EDU
binding in the qualified VT-d fixture; physical providers remain gated. It installs
fresh operating/publication/stop/ready handles and returns only a connect scope,
supervision pipes and kernel-derived instance identity. Publication scopes,
listeners and accepted provider transports are image-bound and mandatory CLOEXEC.
Global protected names remain ungranted; ordinary private IPC is unchanged.
Compiled `service_policy::Launch` descriptions select fixed credentials, entry
arguments, endpoint names and reviewed provider policy. Controlled connection
handles are private inherited directories. QUERY snapshots the live instance;
RESTART_DEVICE can retarget only the original supervisor's directory after old
role loss, with normal grant/retirement limits. Clients explicitly reconnect and
must not replay unknown requests. The small userspace Supervisor helper owns
wait status and descriptors, uses readiness/shutdown deadlines and bounded
cleanup retries, and introduces no automatic restart loop or global registry.
`test-device-userspace` and its UEFI variant exercise controlled copied/shared
DMA/IRQ services, rollback, two live instances and restart. The service quarantine
targets (`test-service-device-quarantine` and `-uefi`) inject missing hardware
readback, collect the driver, and prove retained role/budget charges with peer reuse.
`test-service-instance` checks the production ledger under sanitizers;
`test-service-launch` and `test-service-launch-uefi` qualify live role lifetimes.
`test-service-policy` runs sanitizer checks against the production implementation
and is included in `make test`. The image VM tests also reject a damaged profile.
Use ChaCha20-Poly1305 when a future protocol needs AEAD; no image encryption is
needed here. Private signing keys stay under BUILD_DIR/service-signing/keys with
owner-only access and never enter the kernel or logs. OpenSSL 3.x signs on the host;
pinned Monocypher 4.0.3 verifies in GPR-only kernel code. Preserve vendor hashes.
`make -j32 test-service-signing` is in `make test`; `test-service-images` and its
`-uefi` variant boot valid/tampered images sequentially on two KVM vCPUs. Include
explicit WAITPKG/AUTO/masked-fallback service checks for architecture changes.

## Device protection development

The general-admission foundation is in `device_admission.hpp`/`admission.cpp`.
`make test-device-admission` runs sanitizer coverage and kernel compilation; it
is included in `make test`. GroupClaims requires one externally serialized index
per pinned complete catalog and caller-owned lease/lifecycle storage. Trusted
providers must verify every group member; release requires reclamation and reuse.
The EDU runtime consumes this group gate with real acquisition/resource tokens,
whole-unit requester coverage and live bridge/ACS checks. There is no per-device
group bypass. `test-device-groups` and `test-device-groups-uefi` run positive and
ACS-disabled refusal profiles sequentially. Only the host fixture programs known
Q35 root-port ACS controls before firmware runs; the guest observes normal catalog
evidence. Retain qtest/readback logs. Independent manager delegation and physical
providers remain gated; host synthetic evidence is not hardware qualification.
`test-device-multifunction` and `-uefi` additionally place both EDU functions in
one slot, require exclusive whole-group ownership, then exercise DMA/IRQ after
retirement and regrant to the other function. These use normal catalog/provider
paths and require empty grant/arena accounting; they do not qualify a reset.
Read the foundation section in `docs/device-protection.md`.
The laboratory device ABI is version 3: PREPARE publishes one IRQ descriptor and
the fixed grant-owned DMA arena's VA/IOVA/size. There is no separate DMA FD.
Managers enumerate a bounded catalog view and select exact epoch/record/policy
IDs for LEASE. SCOPE returns an immutable single-record view bound to the same
manager incarnation/image; inherited views confer no authority. Views can only
narrow the trusted bootstrap candidate set. Driver launch uses one-use tickets.
Device userspace tests exercise full-table and failed-copyout rollback, setup
with one free slot, and retirement with retained IRQ references.
STATUS/ARM and REVOKE stay on the caller's CPU. The short event lock protects
published phase/charge snapshots and serializes ARM with IRQ/activation/revoke;
none of these operations waits for the per-grant cleanup mutex. Device retirement
tests require status/revoke progress during an injected busy-device drain.
Each laboratory device has a boot-owned cleanup worker, separate from unit fault
intake. Idle/sanitize and IRQ-retirement waits hold only the affected grant mutex;
table/queue submission is serialized, but owned completion tokens wait outside
the unit mutex. Normal batches preserve sixteen command slots for the two
grants' containment work; update this bound with grant counts/command shapes.
`test-device-queue` and `test-device-queue-uefi` use `IOMMU_QUEUE_TEST=1` to
qualify live queue pressure: 238 valid descriptors, retryable ACTIVATE EAGAIN,
active DMA/IRQ progress, five reserved cleanup entries, host-resumed completion
and successful retry across three wraparound rounds. Retain IQH/IQT and consumer
control readbacks. The fixture owns an unused IRTE and boot-long completion token;
it adds no public ABI and is absent from normal builds.
BIOS/OVMF retirement
tests require independent activation, DMA/IRQ and attributed-fault retirement
while another device is stuck draining.
The EDU provider performs identity readback after CPU alias retirement and before
idle/sanitize. The maintained QEMU fork includes a one-shot held-doorbell fixture
and a missing-readback fixture. Retirement targets require actual readback flush
and safe reuse; `test-device-readback` and `-uefi` require READBACK quarantine and
retained backing after late DMA rejection. This is emulator-provider qualification.
`test-device-unit-containment` and `-uefi` inject primary fault-log overflow with
two active drivers. The runtime closes the unit, disables its bus masters,
quarantines both arenas and keeps translation/IOAPIC remapping active; new leases
fail while OS/keyboard progress continues. Other fault errors, unknown source
ownership and uncertain invalidation retain fail-stop behavior. Unit recovery is
not implemented. D4's earlier overflow fixture retains its fail-stop contract.

General management P1–P4 adds an immutable epoch/record catalog and a firmware-derived
resource tree on complete discovery. Read the implemented P1–P4 contracts in
`docs/device-protection.md`. Root/bridge ownership, exclusions and resource conflict
checks are generic; only explicit fixture adapters know Q35 identities/extents.
`test-pci-catalog` and `test-pci-resource-plan` are sanitizer host tests in `make test`.
The tree imports assigned windows; it does not authorize relocation or userspace grants.
`pci_acquisition.hpp` defines the trusted provider protocol. Complete extents are
reserved before quiescence/probing; terminal failures retain claims. EDU exercises
this path; variable-size pci-testdev stays an explicit discovery-only exception.
`iommu_takeover.hpp` requires a complete epoch and trusted whole-unit handoff before
engine initialization; requester membership gates DMA/MSI programming.
`test-iommu-takeover` is part of `make test`. Successful planning may contain
refused units: unsupported capabilities close their segment and group-connected
units after complete routing/aperture checks; providers cannot run on them.
Ambiguous routing and unresolved firmware obligations still reject the whole plan.
Multi-unit/segment planning has host
coverage; active BIOS/OVMF qualification includes one or two VT-d or AMD-Vi engines in one
segment. The two-engine QEMU fixture is opt-in (`tunix-split-devfn=24`); tunix
binds units through firmware scopes. Only the owning engine installs the IOAPIC
bank; PCI-only units require no fabricated IOAPIC requester. Run
`test-device-multi-unit`, `test-device-multi-queue`, `test-device-multi-overflow`
and their `-uefi` variants sequentially; `IOMMU_TEST_VENDOR=amd` selects AMD.
Queue tests retain both units' hardware head/tail
readbacks; overflow must quarantine only the secondary's 8-KiB arena while the
primary completes DMA/IRQ and regrant. Preserve single-unit regressions. These
are bounded emulator fixtures, not physical qualification. The additional
`test-device-segments`, `test-device-segment-queue`, `test-device-segment-overflow`
and UEFI variants exercise two actual PCI segments on both emulated vendors.
The fork's `tunix-secondary-segment=on` creates a distinct ECAM root; host qtest
assigns its windows/BARs before boot. Require equal BDFs in both complete roots,
real DMA/MSI and retained readbacks. See docs/device-protection.md for bounds. General
physical handoff providers and userspace capability policies are still separate gates.


Read `docs/device-protection.md` and `docs/device-contract.md` before extending
device authority. D0 supplies pure checked-byte/range and lifecycle helpers in
`kernel/device/contract.cpp`; `make test-device-contract` runs ASan/UBSan host
coverage and compiles the same implementation with kernel flags. It is included
in `make test`. D1 adds checked copied MCFG/DMAR/IVRS parsing and read-only
PCI inventory. `PCI_DISCOVERY=auto` is default: use firmware roots and MCFG,
with checked x86 CF8 access only when MCFG is absent. `off`, `ecam` and `legacy`
are diagnostic overrides; general discovery never assumes Q35. AUTO reports
unavailable/partial discovery and continues boot; explicit profiles require a
complete snapshot. Per-root results never publish a truncated root or confer
device authority. The separate Q35 activation harness requires complete discovery. `make test-pci` covers production parsers/scanner under
ASan/UBSan. Run `make -j32 test-pci-discovery`, `test-pci-discovery-uefi`, and
`test-pci-legacy` sequentially: two KVM vCPUs, QMP inventory comparison, userspace
startup, no/Intel/AMD IOMMU firmware profiles. `test-pci-pc` and
`test-pci-pc-uefi` check non-Q35 i440FX AUTO/CF8 discovery against QMP. Namespace
and acquisition targets request LOG_LEVEL=3 for detailed cleanup/window evidence;
normal info output is the compact pre-userspace platform summary. The platform
adapter maps one ECAM
function page at a time; CF8 selector writes are serialized/restored, and neither
transport writes configuration data. Firmware tables are bounded to 16 KiB and
128 indexed records each; unknown records remain diagnostic. MCFG does not
establish root ownership; D2 adds resource claims and namespace integration.
Duplicate capabilities have no usable offset until explicitly resolved.
D2's laboratory path is implemented: `ACPI_NAMESPACE=1` (default when discovery is enabled) enables
pinned uACPI 7.0.0. Read `third_party/uacpi/README.tunix.md` and the current ACPI
lifecycle in `docs/device-protection.md`. The explicit `ACPI_RUNTIME=0` profile
evaluates AML roots/resources with operation-region access rejected and no
`_INI`, SCI/events or `_OSC`. Normal boot uses the full runtime described below.
No physical assignment is authorized by a copied snapshot.
`PCI_RESOURCES=1` requires namespace discovery and ECAM; it imports root/bridge
windows, boot/controller exclusions and ECAM into the resource registry, then
exclusively probes known Q35 EDU/pci-testdev fixtures. EDU quiescence is verified
before clearing BME; ordinary inventory remains read-only. Claims survive any
uncertain hardware result. All other devices remain firmware/kernel owned.
Use `test-acpi-resources`, `test-device-resources`, `test-pci-resources`,
`test-acpi-namespace`, `test-acpi-namespace-uefi`, `test-pci-acquisition` and
`test-pci-acquisition-uefi`; run VM targets sequentially. Acquisition compares
I/O, 32-bit and paired 64-bit BARs (including 8 GiB above 4 GiB) against QMP under
no/Intel/AMD IOMMU firmware, with BIOS and OVMF. Namespace injection, full host,
AUTO, required WAITPKG and masked-fallback service tests passed for D2.
Real physical ACPI takeover/ownership remains a gate before physical assignment;
Physical storage qualification remains gated; the opt-in kernel AHCI backend
and filesystem integration are described in `docs/storage.md`.
`ACPI_RUNTIME` now defaults to `ACPI_NAMESPACE`; `ACPI_HARDWARE` defaults to
`ACPI_RUNTIME`. Normal boot initializes full uACPI with boot-long ownership.
`ACPI_RUNTIME=0` selects discovery-only operation; `ACPI_HARDWARE=0` with runtime
retained supports concurrent restricted evaluations. `test-acpi-runtime` and its
`-uefi` variant explicitly select that profile and check callback lifetime,
self-requeue/free, transitive drain, concurrent evaluation and rejection cleanup.
Hardware-profile failures retain state and stop; they cannot be rolled back by
freeing interpreter objects. `test-acpi-hardware` and its `-uefi` variant test live
regions, `_INI`, `_CID` reservations, `_OSC` rejection, SCI, Notify retirement and
real GPE execution using Q35/i440FX golden fixtures. No production adapter assumes
those chipsets or the fixture BAR addresses. `test-acpi-storm` and `-uefi` use a
small explicit test budget and prove source masking/peer fatal NMI; production
allows 4,096 source interrupts per 100 ms before containment. No deep sleep,
wake, hotplug ownership or native PCI services are advertised.
Firmware/device extents share a boot-long ownership index, and SCI delivery
pauses/resumes around remapper activation. EDU device tests run with live ACPI;
variable-sized pci-testdev acquisition explicitly retains discovery-only operation
because live firmware requires known extents before changing decoding.
Fixed registers map before interrupt publication. `test-uacpi-registers` checks
the two documented vendor patches; review `third_party/uacpi/README.tunix.md`
when updating uACPI. Ordinary table maps remain copies except live FACS.
DataTableRegion remains denied. The EFI memory-map tag is parsed for cache and
protection policy; do not create UC aliases of firmware pages selected as WB.
Optional service-test pinning on the 9950X uses `SERVICE_TEST_VCPU_CPUS=1,2
SERVICE_TEST_HELPER_CPUS=0,8,16,24`, with late-helper repinning before service execution;
`SERVICE_TEST_AFFINITY_REPORT` selects the retained report path.
The user approved proceeding through D6 with VT-d tested on 2026-10-22.
AMD-Vi now implements ordered completions and sleepable interrupt-table
preparation with directed IOAPIC EOI. Preserve the QEMU regression tests; emulator
correctness is independent of host CPU vendor. See docs/amd-validation.md for
coverage. Mutable IOAPIC preparation requires an IF-enabled, BSP-pinned ordinary
thread: submit under the engine mutex, wait outside it, then commit with interrupts
briefly masked. Failed preparation leaves the route masked. `IOMMU_LAB=1`
requires the D2 profile. `test-iommu`/`test-iommu-uefi` default to Intel;
`IOMMU_TEST_VENDOR=amd` selects AMD DMA, IRQ, device lifecycle and NIC profiles.
`IOMMU_INTERRUPT_LAB=1` enables MSI/IOAPIC remapping qualification for either backend.
`test-iommu-interrupts`/`test-iommu-interrupts-uefi` require the fork's CFI/CFIS fix;
vanilla v11.1.2 incorrectly passes compatibility MSI through with CFIS=0.
`test-iommu-overflow`/`test-iommu-overflow-uefi` require bounded fail-stop containment
with both EDU bus masters disabled and backing retained. D3 DMA targets remain
independent. D5/D6 laboratory adapters are qualified; read their current scope before extending them. `test-iommu-scope` includes IOAPIC scope/event-state host checks
and is included in `make test`. Read the current implementation scope in
`docs/device-protection.md`. D7 remains physical qualification. Lifecycle evidence comes only from
kernel adapters, not userspace claims. Every asynchronous publication retains
an enrollment until completion/cancellation is established. Revocation does not
release pending work or DMA backing; reclaimability and safe device reuse are
separate gates. UINTR/FRED remain outside D0-D8.

## UEFI workflow

Install `grub-efi-amd64-bin ovmf dosfstools mtools` in addition to the BIOS tools.
`make disk-uefi` builds `$(BUILD_DIR)/images/tunix-uefi.img` without mounts or host
GRUB installation. The MBR type-0xef FAT32 ESP contains standalone GRUB with the
kernel embedded at `EFI/BOOT/BOOTX64.EFI`; the BIOS image remains separate.
Use `make run-uefi QEMU_CPUS=2`, `run-uefi-headless`, or `debug-uefi`.
`GRUB_EFI_DIR`, `OVMF_CODE`, and `OVMF_VARS` override installed modules/firmware.
Each OVMF VM receives its own temporary variable store; Secure Boot is disabled.

Validate changes to boot, paging or display with `make test-uefi test-keyboard-uefi QEMU_CPUS=2`, plus BIOS tests.
The UEFI smoke target reaches userspace; keyboard coverage checks real RGB pixels.
Test production (`SELF_TESTS=0 SCHED_DEBUG=0`) and high RAM where relevant.
Keep GRUB's protected-mode Multiboot2 handoff and require exited boot services.
The bootstrap identity map spans 4 GiB; the initial allocator stays below 1 GiB.
Never assume EFI places the boot block below 1 GiB or that page 0x8000 is free.

Select AP trampoline storage from usable low RAM. Preserve explicit protected
kernel aliases for EFI-reserved ELF backing. Validate framebuffer tag arithmetic,
exclude its pages from allocation/WB aliases, and use supervisor NX/UC mappings.
The console supports 24/32-bit RGB, at least 640x400, at most 64 MiB, with an
80x25 text grid. Opt-in USB input is described in docs/usb.md. EFI runtime
services and Secure Boot are out of scope.

## CPU and state contracts

- The BSP and each AP run `cpu_policy.cpp` admission before modern C++ code.
  Keep that early translation unit generic and GPR-only. The baseline is the
  hardware portion of x86-64-v3 plus APIC, NX, PAT, RDTSCP, FSGSBASE, CLFLUSH,
  ADX, AES-NI, PCLMUL, SHA-NI, SMEP, SMAP, INVPCID, PKU, and CET shadow stacks; OSXSAVE is enabled by the kernel, not required as a firmware-set bit.
- SMEP/SMAP, INVPCID, PKU and CET shadow stacks are mandatory on BSP/AP.
  CR4.CET requires CR0.WP. KPTI is always enabled. PCID remains optional;
  no-PCID roots use flushing CR3 transitions, but local context flush uses INVPCID.
  IBT and PKS are independent and are not enabled. Kaby Lake does not support CET.
  Initial ASLR uses a non-cryptographic PRNG; secure seeding is deferred.
- Production C++ uses `-mgeneral-regs-only`; modern scalar compiler options
  include BMI1/BMI2, POPCNT, LZCNT, and ADX. `KERNEL_TUNE` defaults to `generic`
  and changes tuning without changing the required ISA.
- Ordinary IRQ handlers and their entire call chains must stay GPR-only.
  Explicit SIMD handlers register with `HandlerState::simd` for private full
  entry/exit state preservation. Thread switches eagerly preserve full state
  even when the interrupt used the fast GPR path.
- SIMD-capable test translation units are explicit exceptions in `mk/kernel.mk`.
  Do not weaken production flags to support a test or an isolated SIMD routine.
- XSAVEOPT is preferred, with XSAVEC/XSAVE fallbacks. Persistent state images
  are initialized; transient images must not use modified-state skipping.
  APs must agree with the BSP's enabled mask and state layout. AVX-512 requires
  both CPUID support and its dependent XCR0 components; it is not mandatory.
- PKRU (XCR0 component 9) is preserved by XSAVE backends. FXSAVE diagnostics
  save it explicitly at offset 512 in a 576-byte image. User/kernel SSPs are saved explicitly; CET enablement is immutable per CPU; do not add supervisor CET components to XCR0.
- PCID, CLFLUSHOPT, PREFETCHW, monitor waits, x2APIC and TSC-deadline are gated.
  With PCID, full roots use tag 0 and restricted roots tag 1, recycled before reuse.
  Shootdowns invalidate both tags through mandatory INVPCID. Keep xAPIC fallback.
- Kernel/user shadow stacks are always active after controlled boot continuations.
  All schedulable threads own shadow storage; CPU entry/IST storage is separate.
  AP shadows are prepared on the BSP before SIPI. Only entry/IST shadow pages and
  the SSP table appear in KPTI user roots. Never retain a writable backing alias.
  Read-only ordinary/COW PTEs must clear dirty to avoid shadow-stack encoding.
- Native ELF/interpreter/DSO SHSTK properties are required. User WRSS is disabled.
  Signals save trusted SSP/PKRU; handlers start with PKRU=0 and sigreturn restores
  interrupted permissions. Keys currently remain zero; assignment APIs are deferred.

## Concurrency rules in the current design

- Current CPU capacity is 32; dense CPU indexes differ from firmware APIC IDs.
  Thread and kernel process-owner objects are dynamically allocated. H1/FIFO
  admission defaults are 4096 threads, 1024 owners and 1024 MiB of charged
  object/stack/xstate storage (`TASK_THREAD_LIMIT`, `TASK_PROCESS_LIMIT`,
  `TASK_MEMORY_MIB`) for all scheduler policies. User-origin creation leaves reserves of 32 threads, eight
  owners and 4 MiB for kernel work. Reservations and retired-but-held objects
  remain charged. Successful reap/destroy immediately invalidates the pointer.
  PID/TID lookup uses a sparse generation-aware index; group IDs remain reserved
  while members exist. Family/group indexes and process incarnation pins survive
  numeric PID reuse. Timer queues are intrusive AVL trees with no fixed capacity.
  Libc uses lazy registry pages with 20-bit slots and 44-bit generations. H1
  arithmetic supports up to 2^20 members; managed kernel VA spans 8 TiB.
  Process/creation-UID task and byte quotas include reservations and retirement.
  Read docs/task-scalability-plan.md for qualification and accounting exclusions.
- Kernel threads share one CR3; user processes own private lower halves.
  Full roots share permanent supervisor ancestors. Always-on KPTI user roots
  share lower tables but expose only isolated entry code/data/descriptors/stacks.
  SMEP/SMAP are required and enabled; entry clears AC before ordinary kernel code. User spaces publish
  active-CPU membership before loading CR3 and clear it after leaving the root.
  User invalidations target that mask; kernel mutations broadcast. Retirement
  waits for acknowledgements before reclaiming frames. No global PTEs are used.
- SYSCALL and user IRQ returns require trusted GS/stack entry and validated
  IRETQ frames. Per-CPU entry stacks and restricted roots must be active before
  SWAPGS/IRETQ; ordinary frames move to thread stacks after switching roots.
  Keep NMI/DF/MCE fatal; their IST stacks cannot be scheduled as
  normal thread stacks. User fault recovery runs in ordinary thread context.
- Clear-child-TID is an aligned atomic release store after thread and shadow-stack
  reclamation. Completion storage stays mapped until an acquire load sees zero.
  Futex bucket locks pin private waiter queues; order is bucket -> wait queue ->
  thread -> run queue. Timer callbacks/predicates never take the bucket lock.
- Off-stack user retirement transfers creator ownership to intrusive retirement
  shards indexed by exit CPU. Scheduler-managed workers drain at most 32 items before yielding; idle
  workers park on events without polling timers. Lookup leases postpone cleanup
  until their final release requeues the task under its retirement lock.
  The last reclaimed task owns process finalization; bulk VM/files/IPC cleanup
  runs on the shard consumer, IRQ teardown uses a scoped BSP transition, then the
  originating shard publishes status independently of its consumer's CPU.
  Clear-child-TID follows stack/root reclamation. Wait claims survive
  copyout; disposition changes and reparenting handle auto-reap without global scans.
- User VA reservations use an augmented AVL region index. Split metadata is
  prepared before mutation, and partial unmap may return ENOMEM. Anonymous
  and immutable image backing origins are reference counted across splits/fork.
  mmap/image reservations populate on demand; resident pages belong to PTE/frame
  references. Lock order is topology lease -> one of 32 page domains -> frame
  bucket. Shared leases carry their original per-CPU reader counter token across
  migration. Copies/faults take shared topology; fork/unmap/protect take exclusive.
  Never retain a direct alias beyond its page domain or drop topology mid-copy.
  Futex predicates remain nonfaulting; admission populates outside queue locks.
- Kernel code never dereferences a raw user pointer. Checked copies use locked
  direct aliases; futex word reads mask IRQs and require the current active space.
- Signal dispositions use a sleeping mutex; per-thread pending/mask metadata and
  membership use short spinlock scopes. Never hold those spinlocks across VM
  allocation/copyout, blocking or RPCs. Exec must allow blocked siblings to retire.
- Lock order is wait queue -> thread -> run queue. No lock may span a context
  switch, and an active stack must never be queued before switching away.
- Spinlocks disable preemption; IRQ-shared locks also mask local interrupts.
  NMI/IST paths do not acquire ordinary locks. Synchronous RPCs hold no caller
  locks and service incoming IPIs while waiting.
- Hard IRQs and deferred callbacks cannot use allocating/blocking memory APIs.
  Deferred callbacks may be preempted but cannot block or issue synchronous RPCs.
- Memory checkpoints may schedule/migrate only at safe ownership boundaries,
  with no locks or retained page-table pointers. Detached prepared frames and
  VA reservations must survive migration and rollback. Heap allocations retain
  the originally selected pool owner even if backing preparation migrates.
- Clock reads avoid globally contended timestamp writes. A common TSC epoch is
  published only after per-CPU qualification and cross-CPU sampling; otherwise
  use HPET/PM reference time. `reference_now()` supplies strict cross-CPU ordering.
- Monitor idle uses a shallow hint, monitor/recheck, and adjacent STI/wait with
  IF enabled. Do not add deep idle or assume optional interrupt-break support;
  QEMU TCG has rejected nonzero MWAIT ECX despite advertising that capability.

## Validation workflow

`test-queued-spinlock` is an explicit opt-in and is excluded from `make test`.
Its sixteen spinning host threads overwhelm the four-core N100; do not run it
alongside VM validation or as a routine background check.

Use the root `.clang-format` for C++ source and headers: four-space indentation,
100-column code, unchanged include order, and expanded control-flow statements.
Separate initialization, publication, rollback, and cleanup into readable blocks.
Comments should explain ownership, invariants, ordering, hardware offsets, or test
intent; keep them consistent with the implementation. Preserve assembly strings
and entry layouts when making readability edits. Formatting needs no special
compiler or runtime dependency; `clang-format` is a developer tool only.

Choose checks based on the changed contracts. For broad kernel/architecture work:

```sh
make -j4 test check-gpr disk
make smoke QEMU_CPUS=4
make test-platform test-baseline test-faults test-interrupts test-xstate
make smoke check-gpr BUILD_DIR=build/production SELF_TESTS=0 SCHED_DEBUG=0 QEMU_CPUS=4
git diff --check
```

| Target | Coverage |
| --- | --- |
| `test` | Host loader bounds/relocations, region index, console formatting/colors/record concurrency, allocator, heap, ACPI, deferred work, timers, CPU admission and xstate tests; ASan/UBSan where configured; capability-gated real XSAVEC/XRSTOR round-trip |
| `test-service-state`, `test-service-execution` | Private service protocol/state host tests; bounded copied/shared dispatcher/workers, setup, backpressure, cancellation, completion enrollment, shutdown, client timeout/EINTR tokens, malformed replies, unknown outcomes/restart, inherited endpoint lifetime, pool protection and retained-object quota in KVM (two vCPUs by default; `SERVICE_TEST_CPUS=1` for single-CPU coverage) |
| `check-gpr` | Disassemble production C++ objects; reject FP/SIMD use and optional scalar instructions in early CPU admission |
| `smoke` | Boot raw image and require the final bring-up serial marker; boot self-tests run by default |
| `test-platform` | SMP, Q35/HPET, PM fallback, RAM above 4 GiB, sparse APIC IDs |
| `test-baseline` | Reject qemu64 and independently missing BMI2/SMEP/SMAP/INVPCID/PKU/CET |
| `test-faults` | Null/guard/unmapped faults, write and NX protection, aliases and TLB behavior |
| `test-interrupts` | Register return, IST double fault, GP, invalid opcode and unhandled-vector diagnostics |
| `test-cet` | User CET/PKRU enforcement and kernel return/store/alias/guard violations |
| `test-xstate` | SIMD/TLS preservation, SMP migration, forced XSAVE/FXSAVE backends, XSAVEC execution or explicit unavailable rejection |
| `test-kvm` | Actual common-TSC selection, clock monotonicity/migration/timers, warmed TLB replacement and idle wakes; also forced reference-clock/HLT fallbacks |
| `test-userspace`, `test-user-irqs` | Native KVM ring 3, COW/rollback/OOM, clone/TLS/SIMD/futex, signals/suspend/fault context, fork/exit/exec SMP stress and real PIT daemon IRQs |
| `test-sync` | Full userspace suite plus process-private synchronization, deadlines, signals, once exit recovery and wait-backend gates |
| `benchmark-userspace`, `test-user-waits` | Guest synchronization samples/metadata; separate native-host qualification and measurement of production wait helpers |
| `test-keyboard` | QMP PS/2 make/break injection, VGA memory check, canonical/raw input, read signals/cleanup and VFS suite |
| `test-mwaitx` | CPL3 MWAITX qualification, timed/store waits and QMP KVM exit counts; at least two CPUs |
| `test-kvm-monitor` | Native monitor wait entry/return and IPI/timer/work wakeups; explicit QEMU cpu-pm opt-in; at least two CPUs |
| `benchmark` | IRQ entry, concurrent clock reads, bulk allocation/free, shootdown/checkpoint counts and warmed heap; host/KVM by default |

Smoke and regression targets now default to **KVM** with `host,migratable=off`.
CET virtualization needs QEMU 11+ and a supporting host kernel; QEMU 8.2 masks CET
on the historical AMD host even though `/dev/kvm` advertised it. Build the local
emulator first
with `make qemu-build`; every VM target uses `build/tools/qemu-build/qemu-system-x86_64`
independently of `BUILD_DIR` and ignores `QEMU` overrides.
Never fake CPUID support. TCG is retained for intentional baseline rejection.
`QEMU_TEST_CPU`/`QEMU_TEST_ACCEL` control smoke. For a direct KVM smoke test:

```sh
make disk BUILD_DIR=build/kvm
python3 tools/smoke.py --disk build/kvm/images/tunix.img --accel kvm --cpu host --cpus 4 --timeout 45
make test-kvm test-kvm-monitor
make benchmark QEMU_CPUS=2
```

The KVM test targets default to `KVM_TEST_CPU=host,migratable=off` and
`KVM_TEST_CPUS=4`. QEMU's ordinary migratable host model masks invariant TSC;
disabling VM migration exposes it without bypassing kernel qualification.
Native monitor waits need `-overcommit cpu-pm=on` (`--cpu-pm` in the smoke tool),
which disables selected KVM instruction exits and is an explicit test opt-in.
`--require` enforces additional serial coverage markers at boot completion;
successful fallback boot alone must not count as fast-path validation.

Serial logs contain ANSI color codes; the smoke runner strips SGR for marker
matching. `console::printf(Color, format, ...)` colors a whole formatted span;
debug logs color their severity tag. The kernel formatter's `%u/%x` arguments
are `uint64_t`, not hosted printf's unsigned-int convention. Ordinary formatted
output requires CPU-local GS and cannot be used from IRQ/NMI/fatal paths.

`tools/smoke.py` uses a temporary directory, a snapshot overlay, a timeout, and
terminates its QEMU child. A matching expected panic is success for intentional
fault tests. An unavailable optional XSAVEC backend is not execution coverage.
Memory-scaling reclamation checks account exactly for permanently published
CET direct-map split tables via SELF_TESTS counters; those tables outlive the
shadow frames. Do not replace exact frame accounting with a tolerated leak.
Use separate `BUILD_DIR` values for production, fault, and forced-backend builds.
`SELF_TESTS=0` excludes boot test sources; `PERF_TESTS=1` enables benchmarks.

Useful diagnostics: `FORCE_XAPIC=1`, `FORCE_COUNTDOWN=1`,
`FORCE_REFERENCE_CLOCK=1`, `FORCE_MSR_TLS=1`, and `MONITOR_IDLE=0`.
Only one of `FORCE_FXSAVE`, `FORCE_XSAVE`, and `FORCE_XSAVEC` may be set.
If tracing/environment restrictions break LeakSanitizer, use
`ASAN_OPTIONS=detect_leaks=0 make test`; retain ASan/UBSan. Do not disable leak
detection by default on an unrestricted host.

As of 2026-10-14, direct-host four- and sixteen-CPU KVM tests on a Ryzen 9950X passed common
TSC qualification, monotonic reads across migration, timer deadlines, native
MONITOR/MWAIT entry/return and IPI/timer/work wakeups, warmed TLB replacement,
and acknowledged remote shootdowns. INVPCID type 1 with descriptor PCID=0 was
executed on every CPU even though PCIDE was clear. Full SIMD/TLS tests with live
AVX-512 components passed using XSAVEOPT and forced XSAVEC. Reference-clock/HLT
fallbacks, the ACPI-PM reference variant, and production builds also passed;
host tests remain useful; this predates the mandatory CET baseline.

The earlier AMD host and KVM profile reported PCID absent; forcing its advertisement
caused #GP at CR4.PCIDE. The N100 now supplies active-PCID functional coverage,
including TLB/shootdowns and userspace/Bash. Keep the feature-based gate; do not
infer support from generation names or confuse INVPCID with PCID. Recheck actual
capabilities on each machine. TCG timing is not hardware performance evidence.

## Userspace-specific workflow

`make userspace` builds bundled static/dynamic ELFs and the native interpreter; `make disk` embeds them in the
kernel raw boot image. No filesystem is needed. `make test-userspace` defaults
to direct-host KVM with host,migratable=off and four CPUs; USER_TEST_CPUS=16
extends SMP coverage. Use USER_TEST_* to select a compatible KVM CPU and topology.
Smoke targets wait for the selected shell/keytest prompt; interactive keyboard
tests additionally exercise real input, rendering and program exit. Keep generated tooling, objects, ELFs, images and logs under BUILD_DIR.

The bootstrap IRQ grant covers only PIT ports 0x40..0x43 and firmware IRQ0.
Bindings belong to a process, never inherit through fork, and are retired on
owner exit. Registration/ack/unbind retain the BSP-only controller policy; the
hard handler only masks and publishes a sequence. Reviewed PCI/MMIO/DMA/IRQ
grants use the separate device-policy path. Sessions/job control and bounded
shared-memory/POSIX/SysV IPC are implemented; realtime/alternate-stack signals
and full pthread conformance remain unsupported.

## VFS and keyboard workflow

`make run` launches BusyBox `/bin/sh` from init after boot tests; `make run BASH=0`
selects `/bin/keytest`. Focus QEMU's guest
window to type; serial stdin does not emulate PS/2. Enter submits, Backspace
edits, Ctrl-U clears a line, and Ctrl-D submits/returns EOF. Init reaps the selected program
when it exits and does not respawn it. `make test-keyboard` injects actual keys
through QMP and validates serial output plus VGA text memory. USER_TEST_* overrides
select compatible KVM CPUs and SMP, as for test-userspace. A SELF_TESTS=0 image can use
`tools/keyboard_test.py --disk ...` directly without --require-vfs-tests.

Keep file descriptions shared across dup/fork and fd flags separate. CLONE_FILES
shares tables; exec unshares before CLOEXEC. Pin descriptions under the short
table lock, then invoke/release backends after unlocking. A topology read lease
spans pathname walks and backend lookup/enumeration; data/device operations hold
no topology lease. Root/devfs are permanent and immutable; managed namespaces
use owning paths and mutation locks described in the foundations section below.
Cwd is independently inherited; CLONE_FS is unsupported. Read `docs/vfs.md` before
extending the interface, rather than assuming full POSIX/Linux binary compatibility.

Keyboard IRQ1 is kernel-owned and remains separate from the userspace PIT grant.
The hard handler only drains into preallocated storage and wakes the permanent
scheduler-managed keyboard worker. Decoding runs there; the signed userspace terminal service
handles editing and echo. Preserve GPR-only
IRQ chains, ACPI source overrides, bounded controller polling and IRQ-core EOI.

Terminal waits hold no file/terminal mutex while sleeping; signals/termination
wake readers, and checked EFAULT copies must not consume queued input.
Noncanonical scope is VMIN 0/1 with VTIME 0. Sessions/job control and ISIG are
implemented. USB_BOOT=1 routes normalized PS/2 state through the signed input
service alongside USB keyboards; see docs/usb.md. Mouse input, PS/2 LEDs, extra
layouts and general userspace filesystem/device adapters remain deferred.

## VM/isolation/loader validation additions

Anonymous mmap and embedded ELF segments populate on demand. The native
interpreter lives at /lib/ld-tunix.so, with an initial SysV-hash/RELA startup
contract documented in docs/userspace.md. Child is a dynamic PIE using libtest.so;
keytest is a static PIE with compiler TLS. ASLR uses a non-cryptographic mixed
counter/TSC generator; no security-strength entropy claim is made.

Read `docs/runtime-loader.md` before changing runtime loading or libc TLS/fork hooks.
Runtime loading requires the native dynamic interpreter, eagerly resolves fixed
/lib sources, rejects active service roles, and runs callbacks outside its gate.
Final dlclose requires application quiescence; dependency/provider/TLS-destructor
pins retain mappings. IDs never reuse, startup TLS offsets never change, and libc
fork returns EAGAIN for a foreign unfinished loader callback. Process-info BIOS/UEFI
tests run the runtime-loader suite in production builds; retain disk/privileged-exec
and required service-execution regressions for shared loader/lifecycle changes.

Host tests include the production interpreter parser/relocation validation.
Userspace tests require demand/COW race and KPTI/ELF markers. Use a boot requiring
keytest: ready> to include static PIE/TLS coverage. Preserve the active-PCID N100
coverage; forced CPUID or successful no-PCID boot is not equivalent coverage.

## CET/PKU validation update (2026-10-14)

The installed QEMU 8.2.2 masks CET. A local QEMU 11.0.0 was built under
`build/tools/qemu-build/qemu-system-x86_64`; the build script now builds the v11.1.2-based submodule
at that same fixed path for execution tests. The host KVM API exposes CET and its MSRs. One-, four-, and
sixteen-CPU boots exercised supervisor/user shadow stacks, protected IST return,
PKRU preservation and faults, clone/fork/exec/signals, and driver IRQ waits.
Forced FXSAVE (explicit PKRU), XSAVE and XSAVEC userspace tests passed. Kernel
return/store/direct-alias/guard faults were rejected as intended. Production
SELF_TESTS=0/SCHED_DEBUG=0/LOG_LEVEL=0 reaches ring 3 and the keyboard prompt.

This CET test profile selected XCR0=0x207 (x87/SSE/AVX/PKRU), not AVX-512, and
reported PCID absent. Earlier AVX-512 results above are historical; neither
active PCID nor live AVX-512 was validated in this new CET profile. State-layout
selection remains capability-gated. Public key allocation and coroutine/language
unwind APIs and shadow-stack COW remain deferred. Guarded user shadow stacks
grow on a CET push, with page-granular task/UID/global accounting. Fork copies
the surviving task's resident chain; exec and task retirement return its charge. Native nonlocal
jumps are covered in the Bash port update below; IPC is documented in docs/ipc.md.

Pthreads provide lifecycle/attribute/key APIs, reusable ELF TLS,
generation identities, guarded stacks, and autonomous detached reclamation over
precise futex queues and kernel retirement completion. Supported APIs follow POSIX
semantics; the native ABI is not glibc binary compatible. Static/dynamic loaders
share an immutable TLS descriptor through auxv; constructors run after initial
TCB registration. The initial ordinary stack remains loader-owned. Raw clone
retains its smaller prefix contract and is outside pthread lifetime accounting.
`make test-pthreads` aliases the full userspace suite. Keytest's self-test startup
also checks static PIE thread TLS. Keep allocation-failure/accounting hooks under
SELF_TESTS. Libc implements private and process-shared synchronization with
monotonic and realtime waits. Realtime absolute waits retain clock-step
semantics. Ordered atfork and atexit/once recovery follow the libc fork audit.
Read docs/synchronization.md before extending these contracts.

The CPU-local EEVDF profile supports POSIX FIFO/RR base scheduling and the
pthread priority-inherit and priority-protect mutex protocols. Read
docs/scheduler-plan.md and docs/userspace.md for the policies. Keep configured
priority separate from temporary contributions. Preserve checked mutex
ownership, transitive donation, and fair lag during a class change.
Run test-scheduler-model, full-LTO test-userspace and the required/AUTO/masked
service profiles after changing these paths. Benchmark with verified vCPU
affinity and qualified hardware waits.

Hardware-wait enumeration is distinct from CPL3 execution qualification. Libc
probes before constructors, uses at most four independently bounded attempts,
and parks promptly on one CPU. AUTO prefers qualified MWAITX, then WAITPKG,
for event waits, internal metadata locks and shared rings. WAITPKG-backed
mutex/RW acquisition instead uses PAUSE/futex, following pinned N100 comparisons;
MWAITX retains its hardware preference. Explicit modes bypass this AUTO policy
exception but never qualification. If neither backend qualifies, AUTO uses
bounded PAUSE/futex.
When returning to the MWAITX host, follow the open benchmarking checklist in
`docs/synchronization.md#follow-up-rebenchmark-auto-on-the-mwaitx-system` before
extending the WAITPKG mutex/RW exception to MWAITX.

WAITPKG is the normal AUTO backend on the N100; explicit diagnostic modes remain
available. Qualification establishes legal execution, not a universal speedup.
The maintained fork now exposes native MWAITX under guarded cpu-pm/migration
conditions. `make test-mwaitx` checks real CPL3 waits, store/timer behavior and
KVM exit rates on the 9950X. Never force unsupported feature bits to
turn unavailable guest coverage into a pass. See `docs/amd-validation.md`.
`make test-sync` aliases userspace regressions; `make benchmark-userspace` retains
samples/metadata under BUILD_DIR; `make test-user-waits` tests production helpers
in a native host harness. Keep benchmark counters under PERF_TESTS and libc
selection/counters under SELF_TESTS or PERF_TESTS.

For thread-runtime history, read
[docs/historical_notes.md](docs/historical_notes.md). It consolidates selected
past measurements and decisions; use the current userspace, synchronization
and task-scalability docs for contracts and reproduction. Follow the user's next
instruction before starting new implementation work.

## Thread runtime stages 5/6

`pthread_atfork` snapshots up to 128 registrations and invokes prepare in reverse,
parent/child in forward order, outside libc locks. Internal fork lock order is
transactions -> thread/key registry -> active once frames -> named semaphore cache ->
environment -> stdio registry/streams -> allocator -> atexit -> atfork.
Repair sibling once initializers before reclaiming vanished stacks; preserve the
caller's active initializer frames. Application locks are not automatically repaired.
Read the lifecycle audit in docs/userspace.md before adding libc-owned shared state.

Deferred cancellation continues to use marked cancellation points. Async mode
adds a current-task entry consumed at the return-to-userspace gate. Preserve
the ordinary stack red zone and CET shadow-stack state on entry. Suspend
delivery through libc fork and cancellation transactions, restore the caller's
mode after fork, and clear the entry on committed exec. `test-userspace` checks
CPU-bound delivery, mode transitions, cleanup, self-cancel and fork.

`make test-thread-runtime` runs the functional matrix sequentially (1/4/16 CPUs,
forced xstate, CET and production). Userspace tests select CPU-PM for the active
hardware profile by default and can override it in negative cases. Per-thread execution telemetry and runtime
mapping/thread high-water snapshots compile only with SELF_TESTS or PERF_TESTS;
production returns ENOTSUP for TU_ARCH_THREAD_STATS. Do not conflate guest scheduled
wall time with host CPU residency, or mapped virtual bytes with RSS. The benchmark
runner includes AUTO, lifecycle/TLS and xstate metadata; keep raw samples under BUILD_DIR.

## IPC implementation

Read `docs/ipc.md` for the accepted six-stage plan and current scope, and
`docs/vfs.md#descriptor-authority` before changing descriptor operations. Tables
start with 32 inline entries and allocate sparse 32-slot leaves under RLIMIT_NOFILE.
The fd_set ABI and libc fast-path cache have separate fixed sizes. Flags and rights are per entry.
Allocation and final release stay outside the table spinlock. Check required
rights and acquire the file pin in one transaction; never retain slot pointers
across unlocking. Dup/fork preserve rights, CLONE_FILES shares the table, and
exec unshares before CLOEXEC. Attenuation is not revocation of admitted work or
other duplicates. Process credentials and irreversible capability mode now check
path, signal and device admission. Copied channels/pipes and UNIX stream socket
pairs have bounded storage charged to the creator's real UID. Poll/select pin
files and register readiness subscriptions; unsubscribe before dropping pins.
Signals/retirement wake Task::interrupt_wait while tasks_lock protects its lifetime;
wait predicates must never acquire tasks_lock. Source/queue notifications occur
after releasing transport state locks. Read copyout reserves the queue head and
consumes only after success. Read docs/ipc.md for the delivered subset and remaining extensions.
`make benchmark-ipc USER_TEST_CPUS=2` retains VM round-trip samples. RAM copy
helpers use baseline-safe REP instructions with ERMS/FSRM tuning; never pass raw
user pointers or MMIO, weaken checked-copy locking, or enable SIMD globally.


## IPC and shared-memory contracts

Read `docs/ipc.md` for transport ownership and implemented limits. Copied
channels/pipes, poll/select, Unix stream/packet/datagram sockets, bounded SCM_RIGHTS,
native scoped services, shared backing/seals, object-keyed futexes, process-shared
mutex/condition/RW/semaphores, SPSC rings and initial SysV semaphore/message APIs
are implemented, alongside POSIX named IPC and SysV shared attachments.
Ext2 supports named FIFOs and pathname sockets. Devfs provides per-caller
descriptor aliases. Do not claim full POSIX/XSI or Linux binary compatibility.

Last-thread process retirement closes the file-table reference and applies SysV
SEM_UNDO before waitable exit publication, independently of internal metadata
snapshot references. Shared futex admissions retain backing objects and offsets
across unmap/remap. Shared VM page locks follow topology -> space page domain ->
object page domain -> frame bucket. Write sealing counts mapping maximum rights
through split/fork, not only currently writable PTEs. Native shared memory is a
transferable leaf object; endpoints, listeners and scopes remain nontransferable
to prevent reference cycles. `make test-userspace` requires the new IPC markers;
`make benchmark-ipc` retains copied/ring workloads and wait-policy variants.


The IPC compatibility slice now also provides POSIX priority queues, named shared
memory/semaphores, umask and SysV shared attachments. Consult docs/ipc.md for limits:
partial SysV unmapping returns EINVAL, realtime IPC time fields are zero, and
mq_notify remains pending. Named semaphore mapping-cache locks are included after
once and before atexit in libc's fork lock order. SysV attachment references live in Space, copy
on fork and retire with exec/exit; generic whole-range unmap also detaches them.
Do not free attachment metadata before mapped backing references are retired.

## Scheduler comparison workflow

Scheduler comparison infrastructure now discovers immutable guest SMT/LLC masks
and provides PERF_TESTS-only runnable-wait/burst, queue-lock, IPI/steal and slice
counters. `make benchmark-scheduler SCHED_COMPARE_OUTPUT=build/scheduler-new`
runs controlled pinned workloads; `benchmark-scheduler-baseline` retains the IPC
suite. Both preserve existing result directories. Read docs/scheduler-comparison.md
for accounting limits and QEMU's explicit AMD topoext enumeration requirement.
No affinity or fair-policy behavior changes with these diagnostics.

`make test-scheduler-model` (included in `make test`) checks the exact-rational
local/shared accounting models, bounded integer ledger, AVL indexes and combined policy with
ASan/UBSan. Results and source hashes go under BUILD_DIR/scheduler-model.
Read docs/scheduler-model.md for migration debt, shared capacity/affinity and
event-progress limits. The CPU-local runtime adapter supplies real Thread leases,
queue clocks and off-stack handoff. Shared-LLC H2 is opt-in with `SCHED_POLICY=eevdf-shared`; model
service units and observed lag bounds are not hardware benchmark results.
Keep carried service remainders and partial requests across migration/reweighting.
Empty destinations deliberately normalize local lag; this is not global entitlement.
Ledger failures are transactional: never ignore a rejected charge or stale index
after rebasing. A sole accounting member needs no overflow-maintenance quantum.
FairPolicy owns ready/running/delayed/neutral-sleeping membership. Its caller must
retain a real Thread reference across all owned states; extract transfers that
lease to the caller until destination admission or rollback. Never release it
in the inter-queue gap. Retire removes all policy membership before reclamation.
All timestamped operations catch up current service before changing membership;
failed admission can still charge that service. Supply a monotonic queue clock.


## Experimental scheduler runtime

CPU-local EEVDF is the default (`SCHED_POLICY=eevdf`), with 50-us bounded dispatch
protection and bounded LLC assistance (`SCHED_LLC_ASSIST=1`). Set
`SCHED_LLC_ASSIST=0` for the local baseline. `SCHED_POLICY=fifo` retains the comparison policy. Use separate
BUILD_DIR values for policy variants. Read
`docs/scheduler-model.md` and `docs/scheduler-comparison.md` before changing it.
Real Thread leases survive sleeping and detached migration; release them on the
idle stack before retirement. Wake/index/ready publication is atomic under the
queue lock. Queue timestamps serialize remote admissions and charge elapsed
running time, including IRQ/VM descheduling, not host CPU residency. Preserve
bootstrap deferred-work handoffs even when fairness has no competing entity.
Assistance inspects at most two LLC peers and one outside peer, and at most four
ready nodes per push/pull pass. Source-owned 5-ms demand events drive busy pushes;
sole runners and idle CPUs get no periodic balancing tick. Preserve candidate-owned
peer rotations, migration residence, affinity/pin revalidation and detached leases.
Initial placement still scans CPU loads. `SCHED_POLICY=eevdf-shared` selects the
opt-in H2 kernel adapter; H1 remains default. Read the H2 integer/ownership
contracts in docs/scheduler-model.md before changing it. Every domain observation
charges all reserved running slots; only the owner's off-stack handoff releases a
slot. Pending stops are not selectable until Thread/policy publication completes.
Keep the domain lease through blocked and detached states, and revalidate affinity
and migration pins before dispatch or cross-domain publication. No two domain
locks or Thread lock underneath a domain lock are permitted. H2 uses Q32 rates,
preallocated flow storage, bounded matching, per-dispatch protection and a separate
50-us eligibility-event floor. It has different sleep/empty-domain debt semantics
from H1; do not describe it as a shared instance of the CPU-local FairPolicy.
Controlled benchmark output identifies `fifo`, `eevdf-local`, `eevdf-llc` or
`eevdf-shared`; runners verify the compiled policy. The controlled suite now
requires `imbalanced` samples.

EEVDF dispatch protection is a bounded, charged-service experiment controlled by
`SCHED_PROTECT_NS` (default 50000 ns; zero retains H1's strict model, while H2
retains its separate eligibility-event floor and accepted dispatch commitments). Signals/termination, affinity
exclusion and bootstrap deferred work bypass it. Never reset request/debt on
yield or wake. Timer mode is set once after CPU calibration; the timer core
caches the programmed absolute deadline and invalidates it on every timer IRQ,
including early/clamped delivery. Preserve that invalidation when changing
one-shot event handling. `tools/scheduler_variants.py` compares supplied images
sequentially with rotating variant order and validated host/guest LLC placement.

## Scheduler follow-up contracts

CPU capacity is 32. H1/FIFO use dynamic admission (defaults: 4096 threads,
1024 owners, 1024 MiB) for all scheduler policies. Counts include
permanent workers. Kernel ordinary thread stacks are 64 KiB, CET shadows 32 KiB.
Userspace main stacks grow through demand faults/copyout up to RLIMIT_STACK
(default soft 8 MiB, hard unlimited), with a moving reserved 1-MiB low gap.
Fork/clone inherit limits and exec retains them. Libc samples the startup soft
limit for pthread defaults (2 MiB when unlimited); explicit attributes override it.
Preserve demand paging, guard collision checks and compiler stack probes. Run
`test-userspace` for large frames, copyout growth, overflow and fork/exec coverage;
see docs/process-address-space.md#userspace-stack-policy.
VM allocation arenas remain 16; do not equate arena count with CPU count.

`SCHED_TOPOLOGY=1` prefers idle physical cores before idle SMT siblings and uses
bounded LLC locality preference. Prepared AP threads may be queued before online
publication: placement must honor their validated affinity. `SCHED_GROUP_LLC=1`
enables optional process-owned decaying execution hints; default 0. These hints
never change fairness entitlement. Exec resets them; process ownership pins them.
H2 has intrusive task membership, compact scratch allocated only for multi-CPU LLCs,
heap ordering, and a bounded occupied mobile-member cursor. Scratch is prepared
outside locks; matching and rate updates still run under one domain lock.
`SCHED_EXTENDED=1` enables weighted/sustained/cache/fan-in/affinity benchmarks.
`make test-scheduler-smp` runs sequential functional coverage through 32 CPUs;
use a new `SCHED_QUALIFICATION_OUTPUT` for each run. Pinned SMT comparisons use
`tools/scheduler_variants.py --smt --cpus 8`. Read the comparison report for
measured tradeoffs; do not infer host residency or universal fairness from them.

H2 domain locks use preallocated per-CPU queued-lock nodes. Keep local IRQs masked
and hold at most one domain lock: nesting would reuse a live node. FIFO handoff
prevents lock reacquisition from overtaking waiters; it does not bound host vCPU
preemption. Flow/traversal scratch is about 39 KiB per actual multi-CPU LLC and
stays off boot/idle stacks. Scheduler diagnostic snapshots and xstate timeout
reports are SELF_TESTS-only; never print while holding a domain lock.

An H2 owner accepting a preemption to a ready task commits its destination until
dispatch, removal or incompatible affinity. Replanning must not redirect an
accepted handoff indefinitely. The commitment does not release a live CPU slot;
only its owner can acknowledge off-stack. Preserve the host churn regression.

For dynamic task/process work, read `docs/task-scalability-plan.md`. Stages 1–6
implement dynamic admission, indexed identities, queued retirement, intrusive
timers, H1/VA scaling and libc registries. Historical AMD qualification reached
65,536 application pthreads in a 32-GiB guest. This is not N100 capacity evidence
or million-task qualification. H2 remains a bounded experiment.

## Libc IFUNC and porting utilities

Read docs/runtime-loader.md and docs/libc-primitives.md. Native programs and
ports use static PIE or the native dynamic interpreter; the port compiler no
longer links fixed ET_EXEC images. Ordinary relocations precede userspace IFUNC
execution, RX precedes callbacks, and RELRO follows them. Keep interpreter and
early-startup primitives independent of unresolved IFUNC/TLS. Resolvers cannot
allocate, block, reenter the loader or assume constructors/TLS. Selected code
owners retain loader dependency edges; default-scope lookup must not make a
runtime library permanent through the main executable. Preserve application
quiescence before dlclose.

The auxv usable CPU word intersects admitted CPUs and enabled xstate. Future
hotplug must preserve that contract. AVX2/BMI primitives and optional AVX-512
bulk paths use IFUNC; short REP requires FSRM. Keep checked-copy fault/progress
helpers separate. Run test-loader-ifunc, test-loader-protection, test-libc-memory,
test-native-cc and live userspace/service profiles, including AVX-512/FSRM masks,
plus BusyBox/ext2-root regressions. benchmark-libc-memory-host is explicitly a
pinned host microbenchmark, not guest/service performance evidence. Native new
utility coverage emits `userspace: libc expansion strings/options/paths/glob/config passed`.

Stage 3 native readv/writev/preadv/pwritev use one VFS operation over a copied
16-element vector table; never replace them with loops of scalar syscalls.
Aggregate lengths fit SSIZE_MAX, positioned I/O requires SEEK authority, and
backends retain atomic pipe/record/position semantics. ppoll/pselect mask leases
live in the kernel: EINTR defers restoration to signal selection/context return,
while other exits restore directly. If a peer consumed the wake signal, restore
and rescan instead of waiting forever. Preserve the Stage 3 userspace marker,
concurrent scalar/vector pipe tests and positioned ext2 tests. Exact RSS tests
prefault their executable text so link-layout changes cannot masquerade as COW
resident growth; retain the strict equality checks.
Regular writes and AIO carry `RLIMIT_FSIZE` with the checked transfer. Apply it
under the existing inode write reservation after selecting append EOF. Report
`SIGXFSZ` outside backend locks. Run the ext2 and FAT32 write fixtures and the
userspace shared-memory resize tests after changing these paths.
`flock` ownership follows the open file description through dup and descriptor
transfer. Retire it at final slot/transfer close even when a syscall still pins
the description. The inode shard owns whole-file lock state and follows the
descriptor lock when checking `TU_RIGHT_LOCK`. See docs/libc-portability.md.

## Native ports and SDK

Read [the native toolchain guide](docs/native-toolchain.md) before changing GCC,
binutils or the GNU maintainer packages. Use `test-gnu-package-install` to
check live package upgrades and `test-gnu-maintainers` for native source builds.
`test-gnu-bootstrap` additionally compares the second and third GCC stages.

Read docs/ports.md before changing package recipes or target toolchain wrappers.
Read docs/tpkg.md before changing package identity, archive reuse or public ABI
epochs. Keep incompatible kernel/runtime changes and tpkg-target.json in sync.
Test source builds and cross-workspace binary staging with test-ports.
`make ports-plan` checks an existing demo SDK without compiling. Run it
with `TPKG_BINARY_ONLY=1` to require a fully cached selection. Keep exact
archive hashes, exact build provenance and consumer compatibility separate.
Use `abi_revision` for package breaks invisible to ELF. Exercise both
test-tpkg-tools guest profiles for solver changes, and keep signed catalogs,
image registration, capability hashes and driver API matching in agreement.
`make sdk` exports a compiler-version-qualified, relocatable C SDK; shared libc
is a startup dependency, with initial-exec internal TLS and one runtime per
process. The interpreter forwards runtime TLS identities to libc after its
startup-layout lookup. Keep static bootstrap/service builds and IFUNC boundaries.
Sources default to pinned release archives plus ordered patches; fork/submodule
pins remain supported for substantial adaptations. The workflow never resets
source checkouts. Target dependencies use private SDK views; native binaries
must not execute as build-host probes/tests. Preserve package manifests, staging
collision checks, safe parent handling, links and complete recovery coverage.
Services install in /sbin, drivers in /usr/libexec/drivers, ordinary ports in /usr.
For controlled disk driver launch and independent updates, read docs/tpkg.md
and docs/service-identity.md. Run test-disk-drivers and test-tpkg-tools[-uefi]
after changing admission, endorsement records or the installed ABI catalogue.
Persistent root images require explicit refresh; normal builds do not rewrite
them. BusyBox remains the default bootstrap/fallback shell. Run test-ports,
test-sdk-tools, test-sdk[-uefi], existing Bash/BusyBox regressions, loader tests
and required/AUTO/masked service execution after compiler/runtime changes; also
qualify USER_LTO/KERNEL_LTO=1. Build profiles need distinct BUILD_DIR paths.

GNU coreutils 9.12 supplies the reviewed 89-command dynamic profile under /usr.
Read docs/coreutils-port.md, docs/archive-tools.md and docs/libc-portability.md.
Demo selects coreutils and the reviewed archive/compression/text profile
by default; an explicit PORTS= retains bootstrap-only selection. The disk-root
interactive shell is zsh when installed; BusyBox retains /bin/sh and recovery. Run test-coreutils[-uefi], including explicit
LTO, plus SDK, userspace and required/AUTO/masked service regressions after libc
or runtime changes. Native binaries must never run as host configure probes.
Keep ACL support enabled; global sync/mount enumeration and unsupported tools
must fail or remain excluded rather than claim success. stdio_ext keeps FILE
opaque. Recursive FILE ownership uses logical TLS identity, preserves explicit
caller nesting through fork, and needs explicit prompt flushing under input
ownership. fdopendir preserves transferred FD flags/view and readdir batches up
to 14 entries in one page. The fixed tunix_fs_info/utsname layouts back checked
kernel queries: fstatvfs needs STAT rights, pathname queries retain confinement,
and VFS adds attachment restrictions to backend counts. Ext2 observations use
live/canonical counters without forcing writeback. CPU counts come from readonly
auxiliary metadata independently of TSC qualification; they confer no affinity
authority. Preserve kernel GPR-only code and optional libc IFUNC/SIMD dispatch.

Native tpkg transaction, repository and record-lock contracts live in docs/tpkg.md
and docs/vfs.md. Publish staged inodes after the durable intent and retain their
staging links through replay. Finalize package inventory after filesystem
synchronization. Verify the signed catalog, length and object digest before
installation. Protect unmanaged paths and the registered tunix-base inventory. Register
fresh roots from the assembled runtime manifests. Existing roots require
an explicit seed and verification. Shared image metadata such as the Info
menu stays base-owned. Test host source features, exact lockfile replay,
and signed publication with test-ports. Native packages still use the host SDK.
The demo installs sqlite3 and libsqlite3-dev. The matching sqlite3-dbgsym archive stays
in the package cache for explicit installation. See docs/ports.md for
subpackages and reuse of saved Perl and Libtool guest builds.
Run test-tpkg-tools[-uefi] on disposable images. The fixture verifies actual
SQLite rollback, WAL reader snapshots and checkpoints, writer exclusion, process
and VM crash recovery, archive decoding, solver decisions and record-lock
lifecycle. Tpkg initializes its local ext2 database in WAL mode with FULL
synchronization. Preserve SQLite's real POSIX locking, file-backed shared
mappings and fsync. Files::lock precedes the record-lock registry. Release both locks before
waking a waiter or using any file backend. Keep lock ownership bound to the
process incarnation and canonical inode when descriptors alias or exec changes
the table.

## Native Bash port

Read `docs/bash-port.md` for the accepted scope and current status. `make bash-source`
prepares hash-pinned upstream sources under BUILD_DIR without replacing an existing
prepared checkout. Selected libc imports live in `userspace/libc/upstream/musl/`,
with original-file hashes and COPYRIGHT; preserve their upstream formatting. Native
C compilation excludes host libc headers and shares the userspace ISA/state policy.

Keep the `userspace: libc string boundaries passed` and
`userspace: libc allocation/fork passed` and `userspace: libc stdio/fork passed`
guest regression markers. The allocator
uses adapted musl mallocng with native mmap, wait helpers and fork lock repair;
read its contract in docs/userspace.md before extending libc-owned state. A host
Bash build is only an audit aid, never evidence of Tunix binary compatibility.

Formatting uses a sink-adapted musl engine plus native stream/string wrappers.
`make test-libc-format` compares production formatter objects with host libc;
its native host must support x86-64-v3. Guest regressions require
`userspace: libc formatting/conversions passed`. Read the C-locale and integer
conversion limits in docs/userspace.md; general scanf remains pending.
`make test-libc-scan` compares production floating parsing with host libc, including
all four rounding modes. Preserve `userspace: libc floating conversions passed`
and `userspace: libc environment/locale/fork passed` guest markers. Environment
mutation owns only libc allocations and joins the fork lock order before stdio
and malloc. getenv returns borrowed storage; direct environ/putenv-buffer edits
need application synchronization. C/POSIX and C.UTF-8 use immutable locale
combinations with an optional per-thread selection. Regenerate Unicode tables
from the pinned UCD archive described in docs/libc-portability.md. Run
test-libc-wide and test-userspace after conversion or locale changes.


Nonlocal jumps use the native tunix/jump.h register layout and TU_ARCH_JUMP
operation. Keep the same-thread, upward SSP bounds and apply the RSP bound on
the stack being resumed. Alternate-stack exits derive it from the kernel's
saved interrupted frame. Retire only crossed signal frames. Longjmp retains
invocation FP/PKRU state; it does not
perform sigreturn or restore user-supplied xstate. Jump buffers must remain live
and unmodified. Read docs/userspace.md before extending to alternate stacks or
coroutines. Preserve `userspace: libc CET nonlocal jumps/signals passed` coverage.


`make native-libc` builds the archive used by native port probes. `make bash-configure`
uses tools/native-cc.py and ports/bash/config.site; never substitute host libc
results or link host libraries to satisfy missing target APIs. `make bash-build`
builds the static executable under BUILD_DIR/ports. `make run BASH=1` embeds it
as /bin/bash and launches it instead of default BusyBox. BASH=0
selects keytest. Userspace/keyboard/MWAITX/thread-production and scheduler
qualification profiles explicitly select BASH=0 for their existing keytest
coverage; test-bash covers the shell.
`make test-bash` runs the native command suite and QMP PS/2/VGA/EOF tests in a
separate build directory. Native archives must resolve below BUILD_DIR; never
silently search host libraries. Port source copies are keyed by patch identity;
build objects are invalidated when patches, native flags, headers or wrappers
change. The disk package uses native shared Readline and supports job control,
history, completion and eager builtin loading. Run `make -j32 port-test PORT=bash`
and `test-bash-tools-uefi` for its ext2 and interactive regressions.

Preserve `userspace: libc sorting/search passed` and
`userspace: libc account/sleep/terminal/abort passed`. Account lookup reads namespace-local /etc/passwd and /etc/group; the embedded
image supplies real public bootstrap files. Keep caller-buffer publication and
errno rules for `_r`, aligned gr_mem tables, bounded 64-KiB records and explicit
supplementary-group overflow. Enumeration uses atomic byte cursors with private
per-call streams, without a lock spanning I/O/fork. Nonreentrant output buffers
use pthread-key cleanup. Run test-account-records, test-account-database,
test-root-image-tools and test-userspace after changes. Authentication is separate
from these descriptive records; follow docs/multi-user.md.


Path access queries use real UID/GID by default, effective IDs only with
AT_EACCESS. Keep capability-mode directory delegation/LOOKUP checks identical to
other path operations, and preserve the guest marker
`userspace: libc path access/real IDs/confinement passed`. Read docs/vfs.md before
changing access semantics. Shared timeval lives in sys/time.h. Bash uses the native realtime and process timer APIs.
Large here-documents use upstream temporary files on writable mounts. Native getcwd(NULL, size) allocates caller-owned storage; zero
size grows it on ERANGE. Keep its allocation/error tests.

Calendar conversion and strftime support UTC/C locale only; unsupported TZ fails
ENOTSUP. Preserve the native calendar marker and make test-libc-time comparisons.
CLOCK_REALTIME and libc time use the validated boot RTC plus monotonic elapsed
time. Timezone databases and clock setting remain unsupported. Process alarms
and ITIMER_REAL are implemented; see docs/process-limits.md#process-interval-timers. Bash, zsh and BusyBox use the native
sessions/foreground/signals and userspace terminal service.

## D5/D6 userspace device laboratory

`IOMMU_USER_LAB=1` requires the Q35 DMA/interrupt laboratory profile. Both VT-d
and AMD-Vi are supported. Read the D5 implementation section in
`docs/device-protection.md` and `include/tunix/device.h`. Run
`make -j32 test-device-userspace` and `test-device-userspace-uefi` sequentially
(two KVM vCPUs), selecting each IOMMU_TEST_VENDOR, plus qualified hardware-wait,
AUTO and masked service regressions. The descriptor-3
bootstrap ticket creates one scoped manager for two EDU devices. Native
`/bin/edu-drv` uses the authenticated service runtime, direct dedicated DMA
and one reviewed MMIO page. Default boots expose no such authority.
`IOMMU_RETIRE_TEST=1` adds D6 qualification. Run `test-device-retirement`,
`test-device-retirement-uefi`, `test-device-invalidation-timeout` and
`test-device-invalidation-timeout-uefi` sequentially. The runner uses QMP to
configure the maintained fork's host-only EDU-delay/VT-d-queue-stall fixtures
after activation. Require injection readback and actual late DMA callback/failure
counter evidence. Quarantine keeps exactly 8192 arena bytes and one grant record
after owner collection; a real queued-invalidation timeout disables both bus
masters, retains backing/enrollment, sends fatal peer NMIs and halts. Do not turn
these negative profiles into fallback success. EDU has no qualified FLR; busy
reuse failure remains quarantined until reboot. Physical qualification remains
deferred. The fixed two-device scope has a global 64-record budget; general
multi-manager per-UID quotas and recovery/reset policies are future extensions.


## Raw NIC service

Read `docs/nic.md` before changing the first real-device driver. `NIC_LAB=1`
selects the explicit EDU + Intel 82574L/e1000e fixture; `test-nic` and
`test-nic-uefi` run sequential two-vCPU BIOS/OVMF guests against an isolated raw
socket peer, with no host network attachment. The signed NIC role uses UID/GID 2,
private endpoint `ethernet`, one 32-KiB arena and one IRQ. Only RX/TX queue MMIO is
exposed; reset/NVM/PHY/config/IRQ control stays kernel-owned. No ARP/IP/network
stack is authorized in this stage. Physical takeover and AMD-Vi are still gated.
`test-nic-protocol` is sanitizer coverage in `make test`. The common trusted
Provider hooks must preserve EDU retirement/quarantine/queue behavior; run the
existing EDU regressions when changing them. Keep explicit WAITPKG/AUTO/fallback
service coverage alongside NIC tests.


## Normal reviewed NIC startup (2026-10-26)

Normal Q35 boot can acquire reviewed e1000e bindings and initialize the shared
grant runtime with one or two devices, independently of EDU laboratories.
Enroll all DMA domains before enabling interrupt remapping; AMD source tables
are provisioned at that boundary, and late enrollment is rejected. Init starts
the signed NIC role when eligible, retains supervision, and passes only its
connection directory to Bash as TUNIX_ETHERNET_FD=3. `nic-info` validates the
kernel peer and queries MAC/frame size. No automatic restart loop is installed.
Normal boot exposes no legacy device-manager FD. Missing/refused NICs remain
optional. Physical handoff remains unqualified.

`make run`, `run-headless`, `run-uefi` and debug targets default to QEMU_NIC=1
when IOMMU emulation is enabled. The shared tools/run_qemu.py wrapper programs
and reads back the reviewed root port's ACS before firmware runs, retains
BUILD_DIR/normal-nic-acs.json, and preserves the GDB stop for debug targets.
The default NIC uses an isolated virtual hub, with no host network backend.
QEMU_NETWORK=user selects QEMU NAT. The demo NAT root uses DHCPv4 by default.
DEMO_DHCP=0 selects static 10.0.2.15/24 with gateway 10.0.2.2. Ordinary run
defaults to isolated and uses static policy when NAT is explicitly selected
unless ROOT_NETWORK_DHCP=1. Explicit
QEMU_NETWORK=isolated or QEMU_NIC=0 retains loopback-only fresh policy. Read docs/httpget.md for the native streaming
HTTP client, numeric address override, and test-httpget[-live[-uefi]] coverage.
QEMU_NIC=0 disables it. `test-nic-boot` and `test-nic-production`, with UEFI
variants and IOMMU_TEST_VENDOR=amd/intel, test normal engines with real traffic/
replacement and the production Bash client respectively. Existing `test-nic`
continues to qualify the explicit mixed EDU/NIC laboratory.


## EC, PCI INTx and boot allocation (2026-10-28)

Read `docs/acpi-pci-runtime.md` before modifying these paths. Port-I/O EC handlers
install before AML load when ECDT is present and before `_INI` otherwise. EC
transactions have a bounded deadline and retain failed state; `_Qxx` work must
participate in uACPI drain/remapper pause. The initial adapter admits one EC.
Assigned `_PRT` links and bridge swizzling feed BSP-owned shared kernel IRQ lines;
source quiescence precedes subscriber disable/remove. No arbitrary userspace
shared-line authority or `_SRS` reassignment is implemented.
`PCI_BOOT_ALLOCATE=1` is explicit: generic placement/programming, reviewed reset
segment-one QEMU provider only. Claims precede configuration writes; readback
failure retains them. Publish the final catalog only after successful allocation.
Unknown physical devices remain read-only. Native `_OSC` control, hotplug,
power management and suspend/wake are excluded.
Run `test-acpi-ec[-uefi]`, `test-pci-intx[-uefi]`, and
`test-pci-boot-allocation[-uefi]` with both IOMMU_TEST_VENDOR values sequentially.
Host protocol/policy/allocation tests are in `make test`; retain qtest evidence.

## Kernel storage and filesystems

Read `docs/storage.md` and `docs/writable-filesystems.md` before storage work.
AHCI, block I/O, VFS/cache and FAT32/ext2 stay in kernelspace; ext2 supports ACLs
and privileged setuid/setgid execution. `AHCI_BOOT=1`
is opt-in and admits only one additional isolated Q35 controller, leaving the
chipset boot controller untouched. It requires normal IOMMU and live ACPI.
The boot-long group registry is shared with userspace device grants; AHCI claims
are immutable after startup. Fault intake has one consumer per unit and contains
both kernel and userspace owners on overflow. Never publish disk success before
pending fault attribution completes, or reclaim DMA after a mere timeout/BME clear.

`test-block`, `test-block-device`, `test-ahci-protocol` and `test-fw-cfg` are host
sanitizer tests included in `make test`. Run `test-ahci` and `test-ahci-uefi`
sequentially with `IOMMU_TEST_VENDOR=amd` and `intel`; they use disposable disks,
real DMA/INTx/flush, injected errors/timeouts/faults and group refusal. Retain
runner readbacks/hashes. Include production (`AHCI_TEST=0`) and debug boots,
NIC/unit-containment regressions and explicit MWAITX/AUTO/masked service coverage
for shared ownership/fault changes. Live logical sectors are 512 bytes; 4096-byte
logical sectors have host-only coverage. NCQ, automatic controller recovery and
physical storage remain unsupported. Do not enable data disks
or overwrite persistent images implicitly in ordinary build/run targets.

## VFS namespace/cache foundations (2026-10-28)

Read `docs/vfs-foundations.md`. Lookup, open descriptions and cwd hold `vfs::Path`;
copy under the publisher's lock and reclaim displaced references after unlocking.
Dynamic dentries pin ancestry/inodes, inodes pin mounts; destroy callbacks free
only their object. Bootstrap owners remain boot-long. Process exit/failure cleanup
must release cwd, and File destruction must run its Path destructor.

`vfs_namespace.hpp` provides trusted kernel link/unlink/rename, revision checks
and MountBinding publication. Topology readers span walks; rename and attach/detach
take the writer lease. No recursion/upgrade; callbacks inherit the walker's lease.
Ordinary mutations share topology and lock individual directories; inode metadata
has a separate mutex. Enumeration copies full records under locks, then drops
namespace locks before user copyout and advances cookies only after success.
Complete managed directories have a 4096-child limit and 64 hash buckets. No
negative cache is retained. Callers intern inode identities and retain ops/data
backing; explicitly retire children before dropping roots. MountBinding permits
one publication lifetime, preserves detached path pins, and rejects cycles through
both attached and detached cover ownership. It is not a userspace busy-unmount
policy or disk metadata transaction. Root/devfs remain immutable in normal boot.

Native filesystem ABI v2 uses 255-byte names, 4095-byte pathnames and 256-byte
`dirent.d_name`; rebuild libc/apps together. Exec pathname copying uses the same
limit, while PT_INTERP remains 127 bytes. Unsupported node types fail closed.
Ext2 supports owning immutable image snapshots and confined symlink traversal.

The 128-page shared cache pins backend identities, hashes lookups and performs I/O
outside the index lock. Leases hold one page mutex; release before flush or
acquiring another page. Flush retains pins/dirty versions through the durability
fence. Only explicitly unpublished EAGAIN is retryable; other write/fence errors
retain dirty backing and forbid replay. Eight metadata slots are reserved. AHCI
has 32 ordinary request slots plus two writeback slots with boot-allocated 4-KiB
staging; both classes retain one FIFO. Block-cache reads/writes/flush use reserved
submission without runtime staging allocation. Prepare the shared per-device
metadata identity before memory pressure.

Exhausted reserves return EAGAIN;
there is no background retry. Raw userspace IO uses the separately admitted
scoped storage descriptors described below.
`test-vfs-path` is a sanitizer host test in `make test`. SELF_TESTS covers dynamic
namespace reclamation, concurrent lookup/mutation and getcwd/rename, copied
enumeration, mount-cycle rejection and cache concurrency/pressure/failure.
Userspace tests cover long paths/exec and cwd races. Normal `test-ahci` profiles
require real cache read/write/flush with all ordinary slots occupied and ordinary
staging allocation denied. Include both IOMMU vendors, BIOS/UEFI/Bash and
MWAITX/AUTO/masked service regressions. Filesystem-specific edits, public mutation
syscalls and trusted busy-unmount admission are described in
`docs/writable-filesystems.md`.

## Partition discovery and views

Read the partition section in `docs/storage.md` before changing discovery or views.
`partition.hpp` parses bounded primary MBR/GPT catalogs through checked byte
readers. Supply Workspace outside small kernel stacks; output changes only on
complete success. GPT requires both headers/arrays to validate and agree; no
repair or protective-MBR fallback is performed. Extended/hybrid MBR and unsupported
GPT extensions are refused. Discovery grants no mount/device authority.
`ReadOnlyView` pins the parent disk cache, translates all slices to absolute
offsets, and bounds byte reads before copying. Slices survive parent closure.
Whole-device capacity must currently be 4-KiB aligned; partitions need not be.
Views now enforce raw-write exclusion: `cache::freeze` serializes with writeback,
acquires the block media read lease, refuses pinned/dirty/failed cache state, and
invalidates clean pages before first publication. Further owners share the epoch;
last-owner thaw releases admission. Keep derived inode/file/cache backing's view
alive until final reclamation. All partitions share the physical-disk gate;
whole-disk read-only aliases may coexist; selected filesystem volumes instead
share one physical epoch through nonoverlapping leases (docs/mount-filesystems.md).
The gate cannot constrain external host writers or replace hardware isolation.

`MediaGate` lives in the registered block layer. Write/flush admission is charged
before the backend callback and released only after successful request release;
completed, cancelled and quarantined requests remain charged until then. Failed
submission rolls back. Every service class uses this gate; rejected mutations
return busy before backend publication. Direct AHCI transport I/O is private.
No admission/index spinlock spans backend work. Freeze returns EBUSY instead of
waiting for the writeback mutex; freeze/thaw invoke backend barriers under that
mutex and outside the index lock. Frozen cache flush returns EROFS without a
sticky error. No automatic dirty drain occurs.

`test-partition` is an ASan/UBSan production-parser test in `make test`.
`test-media-gate` covers atomic reader/mutation contention; `test-block-device`
covers charge retention, rollback and quarantined mutation refusal. SELF_TESTS
also exercises frozen cache identities. The partition I/O fixture requires
dirty/pinned admission refusal, stale-cache invalidation and last-slice exclusion;
ordinary AHCI failure profiles require uncertain writes to block read admission.
`test-partition-tools` optionally checks util-linux interoperability and requires
`sfdisk`. Run `test-partition-io` and `test-partition-io-uefi` sequentially on both
IOMMU vendors; the explicit AHCI `partitions` profile validates real cached reads
and unchanged disks with a live NIC and keyboard/SCI. Retain `build/partition`
evidence. Four-KiB logical sectors are host-only coverage.

## Read-only FAT32 (2026-10-28)

Read `docs/fat32.md` before modifying the reader or mount backend. `fat32::Volume`
is an allocation-free parser over stable partition bytes; `fat32::Filesystem`
is the trusted mount owner. Preserve ASCII-only case-insensitive matching, exact
non-ASCII matching and CP437 short-name decoding. Malformed/ambiguous names,
dirty volumes and invalid chains fail closed. Read-only fixtures preserve raw
disk bytes. Writable FAT32 is described below; FAT mounts remain noexec and
have no stored POSIX permissions or ACLs.

FAT inodes are interned by physical directory-entry identity in 64 buckets with
1024 retained cache entries per mount. Reset detaches and retires cache references
outside the index lock. Surviving paths/files retain the mount's read-only view,
and therefore raw-write exclusion, until final reclamation. The backend publishes
only root-owned 0555 directories/0444 regular files. New lookups stop after reset;
already opened files remain readable. The mount owner needs external serialization.

VFS `Filesystem::entry` receives File for backend cursor state. Sequential FAT
reads and enumeration use per-open hints; rewind/failed-copy retries revalidate
the cursor against the public cookie. Offset operations use `position_begin/end`:
reserve under a short mutex, release it before I/O/copyout, commit on every path,
and wait interruptibly when busy. Keep descriptor, inode-index and file-position
locks out of backend waits/user copies. MountBinding now accepts explicit
`Filesystem::mountable` backends, with the existing cycle/lifetime checks.
Covered directories must belong to a `Filesystem::mountpoints` backend with
stable dentry identity. Embedded/devfs, managed namespaces and writable disk
mounts qualify; read-only FAT32 mounts reject nested covers.

`make test-fat32` requires dosfstools and mtools, builds with sanitizers/kernel
flags, and checks standard-tool images, fragmented chains and malformed media.
It is explicit, separate from `make test`. `test-fat32-io` and `-uefi` build a
SELF_TESTS=0 FAT32_TEST=1 fixture; run AMD-Vi/VT-d sequentially. The runner creates
disposable MBR/FAT32 disks, mounts `/mnt`, checks userspace reads/concurrent dup
offsets/seek/names, retained-file lifetime, NIC and keyboard/SCI, and unchanged
whole-disk hashes. No host mounts, loop devices or persistent data images are used.
Keep full host/GPR, userspace/UEFI/keyboard/Bash and service MWAITX/AUTO/masked
regressions when changing common VFS ownership/offset contracts. Local results
are under `build/fat32/checkpoint` and `build/fat32/results`.


## Read-only ext2 and ACLs (2026-10-28)

Read `docs/ext2.md` before changing format admission or read-only mounts. The kernel
backend supports a bounded ext2 profile including dir_index and preserved
resize_inode layout (no online resize), 1/2/4-KiB blocks, 128/256-byte
inodes, direct through triple-indirect maps, sparse regular files, hard links and
inline/block symlinks. `Volume::open` borrows a caller-owned Workspace through
final retirement; never reuse it for another open while the volume is live.
Stable partition views pin the media epoch through the last surviving file.
Root remains embedded in normal boot; mounts are explicit kernel operations.

`PosixAcl` validates ext2 version-1 access/default encodings, both external and
inode-body xattrs. Access ACLs must match inode mode projection; malformed metadata
cannot fall back to mode checks. Writable ext2 supports default ACL inheritance,
mutation and ACL-management syscalls. On read-only mounts, VFS
`Filesystem::authorize` and `metadata` callbacks consume immutable state without
I/O/allocations. Every pathname/search/access/open/
chdir/fchdir check must use `vfs::permitted`, preserving real/effective ID selection.
Descriptor rights already admitted survive credential changes.

The common resolver supports at most 40 symlink expansions. The 4095-byte
pathname input limit excludes the terminator and is independent of expanded
length. Walk each link target separately from its suffix. New ext2 symlinks use
Linux's one-block target limit including the terminator.
Capability-directory paths reject absolute and `..` components at every expansion,
not just on the original syscall string. O_NOFOLLOW and AT_SYMLINK_NOFOLLOW have
real link behavior. Public readlink and symlink creation APIs are implemented.
The loader accepts owning ext2 image snapshots with execute/ACL checks. Set-ID
elevation requires non-nosuid mounts and secure exec; it never grants service roles.

Ext2 sizes block-group metadata from the validated superblock and HTree
validation scratch from the checked directory length. Concurrent writes save
only the group leases they request and grow that list between attempts.
Read-only mounts refuse nested covers; writable mounts retain
stable dentries and support explicit kernel mount covers. Unknown features/types fail closed. This is not an exhaustive fsck or
physical storage qualification. Read the documented format flags before creating
fixtures; distribution-default mke2fs features may be unsupported.

`test-posix-acl` is sanitizer coverage in `make test`. Explicit `test-ext2` needs
e2fsprogs/acl and checks production parsing against standard-tool images.
`test-ext2-io`/`-uefi` use a separate EXT2_TEST=1/AHCI_BOOT=1/AHCI_TEST=1 build
and disposable disks. Run AMD-Vi/VT-d BIOS/UEFI sequentially and retain disk hashes,
serial/readbacks and host reports. Include common VFS/userspace, FAT32, Bash,
UEFI/keyboard and required MWAITX/AUTO/masked service regressions. Evidence is in
`build/ext2/checkpoint` and `build/ext2/results`.


## Disk executable snapshots (2026-10-28)

Read `docs/disk-exec.md` before changing image admission or VM backing.
`vfs::Image` preserves permanent embedded addresses, or owns bounded immutable
ext2 bytes plus the source Path/media lease. Lazy VM backings retain the image
through split/fork/unmap. Last release queues an ordinary reclaimer thread:
never destroy the source/cache epoch under VM locks or from IRQ/deferred work.
Charges survive through final backing reclamation. Full copied snapshots have
16 MiB/file, 64 objects/64 MiB globally and 16 objects/32 MiB per effective UID.
Ordinary leased executables and libraries charge only their metadata. Exec uses
a 512 KiB argv/envp budget and resolves up to four shebang levels before commit.
Run test-sdk and test-sdk-uefi for compiler-sized files and script execution.

`Filesystem::image_read` is explicit stable-byte AND stable-metadata admission.
Writable ext2 uses image leases to exclude conflicting writes.
Main/interpreter lookup requires execute/search including ACLs, not file read.
Native ld.so uses read-only `O_TUNIX_IMAGE_SOURCE` leases and atomic image mappings
for DSOs; complete clean pages share canonical backing and data writes use COW.
Legacy `O_TUNIX_IMAGE` retains copied snapshots. FAT32 stays noexec; disk exec
grants no authenticated role.
Set-ID transitions require the secure privileged-exec policy described below. Controlled service launch remains
compiled-embedded only. No automatic disk root/mount policy is added.

Run `test-disk-exec` and `-uefi` sequentially with AMD/Intel IOMMUs. The explicit
DISK_EXEC_TEST=1/EXT2_TEST=1 fixture mounts ext2 at /mnt and /lib and builds
programs absent from USER_ELFS. Require static/dynamic/TLS/COW/permission/rollback,
partial-copy/quota/reclaim and detached-media markers, plus NIC/keyboard/SCI and
unchanged hashes. Retain `build/disk-exec/results` and `checkpoint` evidence.
Run host/GPR, ext2/FAT32, userspace, Bash/UEFI and required MWAITX/AUTO/masked
service regressions. Preserve read-only media admission independently of the
exclusive writable-mount epoch.

## Writable filesystems and disk root (current)

Read docs/writable-filesystems.md before changing current storage or exec policy.
Kernel AHCI/block/VFS/ext2/FAT32 stay monolithic components. Writable mounts own a whole
physical disk epoch; no raw or partition alias bypass. Topology writers serialize
namespace mutation; per-mount reader/writer locks serialize data mutations. Cache
writeback is bounded, uses owned epochs/reserves, and retains terminal failures.

Writable ext2 implements namespace/data/metadata changes, native access/default
ACLs and shared-xattr COW. Image leases exclude writable opens; privileged exec
prepares credentials/secure paths/FDs before atomic commit. Disk images never
acquire authenticated roles. FAT uses mount ownership/masks, no UNIX metadata,
and remains nosuid/nodev/noexec. Ordinary clean close checks all external pins
before detachment; reset remains lazy. Dirty/uncertain media is refused; no journal
in the filesystem driver. Boot-time offline preen is controlled by fstab. Runtime rename atomicity is not power-loss atomicity.

ROOT_DISK=1 adds a reviewed isolated AHCI disk and populates ROOT_IMAGE only when
absent. Default build/data/root.img survives ordinary rebuilds, but make clean
deletes build contents. root-reset explicitly destroys/repopulates; root-check and
root-repair operate offline under the launcher's exclusive sidecar lock. No mounts,
loop devices or host-disk writes. The disk supplies /, devfs /dev, embedded
/recovery; initial authenticated init remains embedded. Refused root uses recovery.

`make demo` recursively selects the normal run path with embedded BusyBox recovery, disk-root zsh and
AHCI, full ACPI/PCI discovery and IOMMU boot, while SELF_TESTS/SCHED_DEBUG/PERF_TESTS,
service demos, benchmark modes and task-scale runs are disabled. Defaults use
build/demo and build/demo/data/root.img, overridable with DEMO_BUILD_DIR and
DEMO_ROOT_IMAGE; normal QEMU overrides still apply. Every demo launch atomically
replaces the selected root, including overridden paths, after complete verification.
ROOT_SIZE_MB selects fresh ext2 capacity (128..32768 MiB, default 16384 / 16 GiB
for Make targets; standalone image-tool/test fixtures default to 128 MiB); it never
resizes an existing image. Ordinary root-image/run still preserve existing disks. embedded_images.def is the
shared recovery/disk file inventory; the image builder checks every staged file's
bytes, permissions and symlink target in the formatted ext2 volume before publishing.
Run test-root-image-tools and test-busybox-root after changing this contract.
Use `make demo-check`/`make demo-repair` for this image, with the same overrides;
plain root-check/root-repair use the separate ROOT_IMAGE default. Abrupt VM exit
leaves ext2 dirty even after sync. Use guest shutdown (or /recovery/bin/shutdown
on older disk images), then close QEMU after power-off. Outside the disposable
demo workflow, preserve root images. Host check refuses an unclean flag even if read-only fsck succeeds.
ROOT_BOOT_TEST defaults to zero: init must not run /bin/root-demo or append
/var/persist during ordinary disk-root boot. Disk-root regression recipes opt in
with ROOT_BOOT_TEST=1, independently of SELF_TESTS. Keep that opt-in when adding
fixtures that rely on the root-demo marker or mutation checks.

Validation: make test test-ext2-mutation test-fat32-mutation
test-fat32-mutation-geometries; test-ext2-write, test-privileged-exec,
test-fat32-write, test-disk-root, test-root-recovery, test-root-shell and their UEFI variants,
sequential AMD/Intel IOMMU profiles, debug boots, readonly/AHCI regressions and
required MWAITX/AUTO/masked service execution. Retain BUILD_DIR evidence and
return codes. Local final matrix is build/filesystems-final/matrix.json.

The completed filesystem qualification is recorded in matrix.json, regressions.json
and last-checks.json under build/filesystems-final. It includes production/debug
AMD/Intel BIOS/OVMF, dirty-root repair/reboot, single-data-disk Bash/PS2 writes,
open-FD/image busy-unmount and namespace races. Required MWAITX and AUTO used
hardware with zero PAUSE fallback; masked execution recorded no hardware attempts.
These are host-local functional evidence, not physical/performance qualification.

## BusyBox port

The `busybox/` submodule uses `tunix_1_36` (upstream 1.36.1). Edit source in the
fork and pin tested commits; publish the fork commit before publishing a new
superproject gitlink. Read `docs/busybox-port.md`.
Default builds embed BusyBox with 28 reviewed applet aliases sharing one immutable
inode/backing. Fresh ROOT_DISK images install hard links to a mode-0755 binary;
never rewrite existing data images on rebuild. Older disk roots missing sh can
use /recovery/bin/sh and its PATH aliases. Init retains signed role authority;
the session-leading shell child is ordinary. BUSYBOX=0 selects keytest; explicit
legacy BASH=0 also does so unless BUSYBOX=1. BASH=1 selects the separate Bash profile.
Do not allow both shell selectors to be 1. The build fingerprints source, native
inputs and tools, verifies the cached ELF hash, and cleans/rebuilds on change.
The sole reviewed applet manifest is ports/busybox/applets; tools/busybox_manifest.py
feeds embedded aliases and disk installation. Preserve inode/link-count identity,
non-setuid modes and conflict refusal. Use test-busybox-default, test-busybox-root,
test-busybox-fat32 and their -uefi variants sequentially. FAT32 remains a data
mount, not a root profile. test-busybox retains its broad disposable ext2 script
and job-control suite; test-busybox-install and test-root-image-tools cover staging
and preservation. Retain build/busybox-stages56-results.json and per-profile logs.
Linux-host applet execution is separate from Tunix applet execution.
Preserve `test-libc-endian`, `test-libc-port`, `test-native-cc`, `test-busybox-host`
and the guest `userspace: native port libc helpers passed` marker. Native wrapper
changes also require Bash regression coverage. Its partial links must not inject
CRT/libc, and executable links must introduce main before scanning archives.


## Terminal service and job control

Read docs/job-control.md before extending terminal/process control. The approved
split places line processing in userspace from the outset; kernel retains session,
foreground and endpoint authority. Direct shared requests must not trust client
PID fields or inheritable mappings as identity. Preserve the installed/default-shell
contracts in docs/busybox-port.md.
The signed terminal-srv role now launches at normal init startup, in a
separate session with UID/GID 3 and no device/launch/publication grants. Ordinary
exec of its image does not acquire its role. The old kernel line discipline has
been removed; kernel VFS calls use the bounded broker in kernel/tty/service.cpp.
Kernel and controlled init/terminal diagnostic writes remain independent.
Run `make test-userspace test-terminal-discipline test-terminal-transactions`.
Service execution/UEFI launch tests accept SERVICE_TEST_MEMORY (512M default).

The kernel owns /dev/tty, O_NOCTTY, TIOCSCTTY, foreground control, SIGTTIN/SIGTTOU
admission, session-leader hangup and orphan-group HUP/CONT. ISIG/NOFLSH/TOSTOP and
VINTR/VQUIT/VSUSP are supported; NCCS is now 12, so rebuild native applications.
Cached orphan status updates only affected groups on relationship changes.
Stop wait events publish only after all live threads park at the user-return gate.
Foreground/owner changes use a sleepable authority gate; data leases never span
input waits. Service and foreground epochs wake readers to recheck admission.
Foreground pins reserve IDs independently of membership. VFS opened callbacks
run after successful descriptor publication.

The native markers include `userspace: controlling terminal/foreground authority/lifetime passed`
and `userspace: terminal service authority/hangup/restart passed`. Tests cover
background I/O, orphan transitions, thread stops, role denial, singleton limits,
blocked-reader service death, EIO/HUP and explicit restart after reclamation.
Init reports later worker death without automatic restart. Request timeouts close
admission and do not replay uncertain work. Keep copied buffers owned until
completion; no user pointers, descriptor locks or file-position locks span waits.

BusyBox's reviewed profile now enables ash job control. The maintained submodule
has a TUNIX_NATIVE-only per-job termios restoration change. `make test-busybox`
drives Ctrl-C/Ctrl-Z, jobs/bg/fg, pipelines and raw-job/shell restoration in a
disposable ext2 fixture. Commit/publish tested submodule work before updating its
gitlink; never replace the fork checkout.

Direct terminal transport is enabled for exclusively owned foreground process
address spaces and FD tables. Read docs/terminal-direct.md before changing it.
Three separately protected pages carry kernel control, client requests and service
responses. Only kernel control may supply client pointers. The coordinator closes
admission and drains/removes service aliases before replacing client PTEs with
prepared zero pages; prepare retirement backing before exposure. Retain closed VAs
until VM teardown, bounded to 128 reservations. Fork inherits fresh closed pages
at the same VAs, including raw/repeated fork, and must enroll afresh. No process
state page is used. CLONE_VM/CLONE_FILES across processes withdraw before sharing;
ordinary threads remain eligible. Descriptor/rights/flags/exec/group/foreground
changes retire affected mappings. Failed enrollment, contention and empty input
use the same service through mediated calls. Never replay uncertain publication.
Exposed direct reads expire after five seconds, consuming uncertain snapshots;
confirmed failed-copy cancellation preserves input. Actual PS/2 tests cover direct
read/cancel and signal-handler reentrancy during expiry. Native tests cover active
service loss, raw fork, immutable control, shared owners, concurrent FD replacement
and reservation exhaustion. Preserve `build/terminal-direct-results.json` evidence.
`test-terminal-transactions` covers connection correlation, failed-copyout
preservation, exposed-delivery uncertainty and stale acknowledgments under sanitizers.

## Recoverable userspace copies

Read `docs/checked-copy.md` before changing the helper or direct service dispatch.
`TU_AT_CHECKED_COPY_V1` publishes an immutable RX user helper; `tunix_copy_checked`
returns bytes not copied and never changes errno. Ordinary memcpy is unchanged.
The leaf uses REP MOVSB, with recovery only for data-access page faults at that
exact instruction, after normal demand/COW resolution. PKU is enforced; CET,
reserved-bit, instruction-fetch and unrelated faults retain normal handling.
No process-wide signal handler or per-call syscall/registration is installed.

The helper is preserved across fork, replaced on exec and cannot be unmapped,
made writable or re-keyed. Keep the native tests' observed interrupted-REP check,
nested handler fault, partial residuals, PKU denial and concurrent VM mutation.
Run test-userspace plus required MWAITX/AUTO/masked and UEFI service tests after
changes. Successful copying is not proof of connection authority or message
atomicity; preserve the terminal direct publication/revocation protocol.

Read `docs/platform-drivers.md` before adding device/platform quirks. Keep board
identities and firmware policy out of generic IOMMU mechanisms. Native DMAR/IVRS handoff requires the firmware, ownership and device
checks in docs/hardware-discovery.md. Record hardware qualification separately from code
availability and preserve the approved fail-stop policy for unexpected firmware DMA.
Read `docs/hardware-delegation.md` when placing hardware drivers in services:
qualify direct grants at actual isolation boundaries, retain mediated backends,
and distinguish DMA containment from independent reset/reuse qualification.

Read docs/terminal-screen.md before changing terminal rendering. ANSI state lives
in the signed terminal service; the kernel accepts bounded copied cell updates.
Run test-terminal-screen and sequential test-top/test-top-uefi for screen changes.
Physical VTs decode UTF-8 by default. Keep width decisions aligned with libc,
retain split sequences per VT, and keep PTYs byte-oriented. Run
test-busybox-default and test-busybox-default-uefi sequentially for VGA CP437
and GOP glyph coverage. See docs/terminal-screen.md for the supported font and
fallback behavior.

## Hardware observation work

Follow docs/hardware-observation.md for the approved ongoing sequence and
docs/hardware-observation.md for implemented contracts. Native syscall 550 reads
boot-published CPU/PCI/block geometry and generation-checked USB2 and media catalogs.
Writable views publish partition metadata only under media exclusion; mutation and
owner release invalidate it. Shared read-only discovery/slices retain one catalog
until their final reference retires. VFS publication owns writable-mount flags;
read-only mount associations are pending. BLOCK_MEDIA and PARTITION share a generation.
Detail kinds preserve the v1 request and base record layouts; queries confer no device authority.
Basic unconfined queries are allowed; confined queries fail until explicit delegation
is implemented. lscpu/lspci/lsblk/lsusb are aliases of the native utility ELF. Run
test-hardware-commands, test-usb-inventory, test-block-observation, partition I/O,
ext2/FAT32 writable-mount tests, and sequential USB runtime profiles on both
IOMMU vendors/firmwares, and production process-info BIOS/UEFI tests
after query/presentation changes. Preserve existing persistent roots; new utilities
remain accessible under /recovery/bin there.

## Kernel log retention

Read docs/kernel-log.md before changing KLOG capture or native log descriptors.
Writers allocate nothing and never wait on reader-owned locks; a separate worker
notifies readers. Preserve explicit unknown timestamps, loss/truncation, snapshot
EOF, failed-copyout retry and privilege rechecks. Fatal/NMI output remains separate.
`test-log-ring` and `test-kernel-log-command` are in `make test`; run
`test-kernel-log` and `test-kernel-log-uefi` sequentially for live descriptor/command
coverage, and repeat with LOG_MIRROR=0 for console-independent retention.

## Pager and terminal viewport

BusyBox less is a reviewed applet; see docs/busybox-port.md. Its bounded display
cache reports exhaustion, and raw escape passthrough/resize remain disabled.
TIOCGWINSZ queries the signed terminal service's actual logical viewport; it is
not a hardcoded libc success. Preserve unchanged private message layout and
read-only background semantics. Run test-less and test-less-uefi sequentially,
plus test-terminal-screen and test-busybox-host after pager/fork changes.


## Process mount namespaces and compatibility views

Read docs/mount-namespaces.md and docs/observation-compatibility.md before
changing topology or servicefs. Process-wide FsContext owns namespace/root/cwd/
umask; fork shares topology and copies context, exec preserves the view, and
entry requires one actual kernel task (libc quiesces its hidden reaper). Namespace
handles carry independent inspect/copy/join rights and mandatory CLOEXEC; IDs are
observations. Shared/slave events use atomic bounded fanout. Paths retain exact
attachment identity, including original directory-FD traversal after switching.
Local namespace/backing leases replace global locking across backend I/O. Remote
open preparation runs after those leases drop; never add service RPC under them.

Normal init starts signed role 6 and delegates its fixed /proc-/sys factory to
root consoles via TUNIX_COMPAT_FD=4. Non-root callers require a compat-view grant. compat-run clones/isolates/enters before exec;
normal boots have no compatibility mounts. The provider receives public request
keys, no caller credential authority. Provider exit retires every cloned attachment;
completed snapshots retain backing, provider pins and budget charges. Restart is
explicit; old paths cannot retarget. New root images contain commands/anchors;
older images are preserved (see recovery commands in the compatibility document).

Run test-compatibility-service[-uefi] and test-compatibility-root[-uefi] sequentially,
plus test-userspace, make test and required hardware/AUTO/masked service execution
for architecture changes. Keep filesystem-instance budget tests and signing tests
in sync with role ceilings. BusyBox sysctl is a real upstream source-port check;
the native read-only service does not authorize arbitrary mount or sysctl writes.


## Loadable service adapters

Read docs/service-dispatch.md before changing callback registration or binding
retirement. Explicit native registrations pin the loader module/dependency closure;
atomic generation/count admission excludes unregister/reuse races. Unregister
closes admission, returns EBUSY while calls remain, and runs retryable cleanup
outside registry/loader locks before final code release. Binding RELEASE retires
only the exact process-owned binding and preserves the application FD. Libc fork
disables inherited registrations and retains their pins until exec/exit; fresh
registrations use remaining slots. Raw fork retains the loader's restriction on
fresh loading. Active optional dispatch checks PID; empty/built-in dispatch adds
no identity syscall. Run test-userspace and test-service-stream[-uefi] sequentially.
PERF_TESTS wake attribution and warmed placement screening are documented in
docs/service-dependencies.md. Preserve EEVDF policy/accounting and distinguish
aggregate lifetime wake counters from per-request causal traces.


## Documentation maintenance

`make docs` / `make doxygen` builds project-owned API/source indexes and Markdown
pages with docs/doxygen/Doxyfile. Output defaults to build/docs; DOCS_OUTPUT and
DOXYGEN are overridable. Inspect warnings.log and keep the build independent of
kernel/VM startup. docs/index.md is the entry point; docs/guides topic pages own
the sidebar hierarchy through @subpage IDs. Assign each guide one parent and
verify generated navigation when adding or moving pages. Keep current contracts in
subsystem guides, dated qualification in validation reports and only unfinished
work in plans. Public header Doxygen comments should state ownership, units,
caller context and failure semantics. Avoid duplicating obvious declarations or
reformatting vendored upstream code. For comment-only source edits, verify token
equivalence and build the documentation rather than rerunning unrelated VMs.

## Shared-memory resize

Read docs/shared-memory.md before changing shared backing, VM admission or futex
keys. Named objects support live resize; fixed native/service/DMA objects do not
acquire resize authority. Object publication closes before reverse-map snapshots;
Space admission counts drain existing topology leases and block new ones. Never
wait for extent completion with topology held. Resize bypasses admission only
while owning its closure and visits one space at a time. Keep fork child topology
closed during index/table publication. Truncated keys retain frame pins, become
permanently invalid and wake with EFAULT; regrowth cannot revive them. Preserve
PRIVATE key identity and combined-event behavior. Run test-shared-resize with
1/4/16 CPUs, its UEFI variant, test-userspace, host tests and qualified service
execution AUTO/masked/native profiles. Benchmark separately with verified host
affinity and no concurrent builds; defaults target the 9950X.

## NVMe storage

Read docs/storage.md and docs/nvme.md before changing block contracts or NVMe.
The driver lives in kernel/drivers/storage/nvme and reuses block::Device, per-media
ownership, the cache and FAT32/ext2. NVME_BOOT is opt-in; demo ROOT_TRANSPORT=nvme
selects NVMe while AHCI remains the default. Root selectors reject ambiguous
transport/unit matches rather than selecting registry device zero.

Preserve exact-prefix batch admission, capture-before-scan activity waiting,
write snapshots, per-namespace cross-queue flush barriers and retained uncertain
tickets. Ordinary poll contention requires retry, not parking on I/O activity.
NVMe explicitly selects an 8-MiB DMA arena and negotiates up to 256-KiB ordinary
requests; other domain users retain the 2-MiB default. Preserve 64-KiB prepaid
progress by splitting only unsubmitted spans. CPU-selected lanes own software
ledgers and queue workers; a short namespace epoch policy orders flushes across
lanes. Queued flush cancellation retains the boundary until preceding charges
retire. Register MSI-X handlers on the owning CPU through the BSP control API
before changing hardware destinations; retired vectors never migrate.
Remapping slots 48..55 are reserved for NVMe. Run test-block-order and
test-block-large, and require actual completion IRQ CPU masks in live tests.
No automatic reset/replay or storage hotplug is implemented. Raw userspace
storage authority is provided through the scoped kernel descriptors below.

Run test-nvme[-uefi] with both IOMMU vendors and the fault/refusal profiles in
docs/nvme.md; include two-controller/four-CPU and single-queue coverage.
Run test-nvme-fat32[-uefi], test-nvme-ext2[-uefi], power-root tests with
ROOT_TRANSPORT=nvme and POWER_MIXED=1, plus AHCI regressions and service-execution
profiles. All VMs run sequentially. Hardware readback, disk hashes and independent
filesystem checks complement guest markers. nvme-hardware-uefi builds an exact
N100 read-only probe/USB shell; it never deploys a boot entry. Physical write
qualification requires a separately selected destination. The explicit
nvme-persist-uefi profile binds raw GPT GUID/ext2 UUID hex values, validates the
TUNIX label/clean layout, and mounts only that partition at /mnt with nosuid.
Its immutable backend write window rejects writes outside the partition before
staging; other namespaces stay closed. Default native builds remain read-only.
Run test-nvme-write-window and test-nvme-persist-uefi (same UUID arguments) for
window/refusal and two-boot filesystem checks. See the hardware report for current
native status; do not infer it from emulator success.


## ext2 indexes and licensing

Original Tunix code uses GPL-2.0-or-later; third-party licenses stay intact.
FreeBSD HTree/hash adaptations retain BSD-2-Clause/RSA-MD notices and pinned
origin/hashes under third_party/freebsd-ext2. Do not infer that a later GPLv2-only
import grants the combined kernel an "or later" distribution option.

Read docs/ext2.md before changing HTree or resize_inode admission. Inode 7,
reserved GDT extents and its non-prefix indirect page are structural metadata;
never treat them as allocatable file data. Indexed lookup proof requires unique
node/leaf coverage and correct hash placement, then collision-chain duplicate
checking. Cache entries are atomic and valid only under the existing stable-media
or shared/exclusive I/O contract. Staged dirty changes and edit retirement must
invalidate them, including failed preparation. Keep index edits within the
64-page mutation budget and preserve poisoned-mount behavior after publication
failure. Run test-ext2-index/test-ext2-mutation and indexed AHCI/NVMe profiles
sequentially on both IOMMU vendors. Native writes require the explicitly selected
persistence profile described above; ordinary native probes stay read-only.


The installed N100 root profile is `n100-root-uefi`, with explicit raw GPT/ext2
UUID arguments as documented in docs/nvme.md. It shares the bounded native write
gate and uses partition 3 as `/`; ordinary probes remain read-only.
`tools/root_bundle.py` stages the complete recovery inventory and a hashed
installation manifest without touching a disk. Keep Linux the default and the
separate `tunix-root` GRUB entry when refreshing this installation. Run the
`nvme_persist_test.py --root` two-boot fixture after root-profile changes.


Physical ACPI power-button requests are coalesced for root PID 1 via
TU_POWER_TAKE_BUTTON; init launches /bin/reboot (ENOENT recovery fallback).
Never reset or flush filesystems from SCI/AML callbacks. test-power profiles
include QMP button injection; root profiles with LOG_DISK=1 verify saved logs.
The N100 root target enables LOG_DISK: /recovery/bin/dmesg --record writes a
new /var/log/kernel-NN.log (16 slots, 4 MiB each, fsync per batch). Archive logs
from Linux before deleting them. A read-only fsck pass does not clear a dirty
superblock; verify state explicitly before native writable admission.

## Randomness and spawn

Internet address/resolver APIs are documented in docs/network-addresses.md.
Run test-libc-network, test-netdb-lookup, test-network-dns-tool and test-userspace
after parsing/ownership changes; run the NIC matrix for libc/provider integration.
Caller namespace files are never cached globally. DNS admission must not require
management rights. Init uses ip dns load for optional native policy; resolv.conf
is explicit import/export only. Keep numeric/localhost lookup independent of DNS.

Read docs/random.md and docs/spawn.md before changing these APIs. Crypto lives
in kernel/crypto; preserve the FreeBSD notice/provenance and consult LibreSSL
before adding primitives. Hardware readiness requires successful source output;
RDSEED is preferred, CPUID absence permits the approved RDRAND fallback. No
clock-only or unprivileged-input seeding. Preserve rekey/counter reservation,
checked copy boundaries and full-state preservation around explicit SIMD code.
Spawn uses normal fork/exec and a private CLOEXEC error channel excluded from
all action descriptors. Run test-fortuna (host libcrypto development headers),
test-userspace and service execution profiles, plus production disk-root coverage.

## Network runtime foundations

NETWORK_OWNERS selects startup-fixed 1/2/4/8/16 socket owners (default two),
independent of up to two NIC interface owners. NIC_TEST_CPUS selects functional
multi-NIC VM CPU count; verified guest placement is not host affinity or scaling
evidence. OwnerMatrix lanes allocate for the active count before publication;
join all producers/consumers and drain pins before reclaiming storage. Established
TCP lookup uses separate tuple shards; writers lock port then tuple, and a missed
lookup rechecks the tuple in that order before listener fallback. N7 is complete
within the bounded virtual profiles; read `docs/network-benchmark.md` for final
measurements, bottlenecks and qualification. Read docs/network-configuration.md
before changing N8 management, init startup or retained IPv4 ID history.

### Configuration authority

Management descriptors retain exact provider incarnations and independent inspect/configure
rights. Ambient configure admission requires eUID 0; retained descriptors may be
attenuated/delegated into confinement. Configuration replacements require exact
nonrecycled generations. Owners validate bound sockets and pending handshakes,
then drain actual TX completions before installing private snapshots. Unknown
retirement stops the provider; never replay uncertain mutations. Keep source/domain
IPv4 ID histories independent of interface reconstruction and NIC queue counts.
Production startup/restart waits 120 seconds after proven exclusive queue admission;
only the isolated NIC_MULTI_TEST fixture uses zero startup delay. Run
`test-network-configuration-root` for real recovery timing and installed ext2 tools,
plus host configuration/history tests and protected multi-NIC/owner profiles.

### Direct socket bindings

Network bindings use one process/provider group with per-owner lanes and append-only
membership controls. Never reuse a closed member control or reset an unknown lane
credit. Grouped direct wire uses interface ID 4; retired ID 3 returns ENOTSUP
before publication so older libc can fall back. Never reuse a wire ID for an
incompatible layout. Kernel FD storage is sparse under RLIMIT_NOFILE; broker record backing
also grows in bounded segments. Run test-segmented-slots, test-network-direct,
test-userspace and test-nic-mq[-uefi] after these lifetime/capacity changes.

### Multiqueue fixtures

NIC_QUEUE_PAIRS selects reviewed modern virtio capacity (1/2/4/8/16); the test's
NIC_TEST_QUEUES selects actual TAP pairs. NIC_MQ_MODEL=mixed exercises e1000e plus
virtio asymmetry. A temporary unprivileged network namespace supplies TAP FDs;
no host routes/interfaces change. Each pair has a pinned driver worker; one
remapped MSI-X route currently wakes all workers. No RSS offload claim.

### Owner handoff and notifications

Distributed SYN owners retain children through transactional remote accept. Close
must adopt committed cookies before retiring unaccepted tickets. Worker events
cover cross-owner publications, packet credit returns and timer/FD readiness;
provider capture precedes direct-binding scan requests and parking. Run multi-NIC
coverage with 1 and 16 owners after changing this capture ordering.

### Shared queue lifetimes

NIC lanes use two backing objects grouped by writer, with six component mappings.
Never consolidate opposite-writer pages into the same growable shared object.
Only the SharedEvent consumer clears armed; a delayed producer must not consume
another wait's arm. Kernel combined waits recheck the retained durable predicate
at the final park boundary. Signal delivery rechecks group stop/exit under the
task lock before clearing interrupt_requested. The native event tests include
sixteen-consumer fanout; NIC tests require repeated complete provider stops.

### Benchmark selection

`make benchmark-network NETWORK_OWNERS=2` runs the qualified two-vCPU harness.
Keep 1/2/4/8/16 owner comparisons sequential, with verified same/split LLC and SMT
placement and no builds during sampling. Default direct spin budget is one brief
wait; large checksum blocks use AVX2 where compiled. NIC_BATCH=1 is an explicit
comparison option, not the default. Local checksum timing has its own
`benchmark-network-checksum` target and is not service-throughput evidence.

Read docs/network-runtime.md and docs/network-service-plan.md before extending the
network service. N1 owner queues/lanes, immutable packet pins and indexed timers
are private trusted-process objects, not the NIC wire parser. Preserve publication
pins, producer/owner roles and deferred allocator-owner reclamation. Run
`test-network-runtime`, host-supported `test-network-runtime-tsan`, `test-userspace`
and required/AUTO/masked service profiles for changes to these lifetime rules.
N2 controlled role-8 delegation and protected shared NIC queues are implemented.
N3 adds per-interface Internet owners; read docs/network-internet.md before changing
ARP, IPv4/ICMP, reassembly or packet routing. Normal boot starts a loopback-capable provider, with optional delegated NICs and
static interfaces-file policy; UDP/TCP sockets and direct data I/O are implemented. Mapping authority and device
retirement remain external prerequisites; never reclaim on a timeout.
Run test-network-nic-queue, test-network-nic-queue-tsan and test-userspace for these
primitives. The e1000_queue.hpp engine is used by the existing copied NIC endpoint;
run test-e1000-queue and sequential test-nic[-uefi] with both IOMMU vendors after
descriptor changes. The live multi-NIC fixture now exercises both the protected transport and Internet
owners; same-process tests alone do not qualify shared hardware traffic.

Controlled hardware supervisor directories retain exact catalog epoch/record
identity across restart; never replace this with policy-only free-device selection.
The service ledger's per-device retained slots survive grant release until final
process reclamation. NIC has four role slots for two bindings, two retained slots
per binding. `test-nic-multi[-uefi]` checks two copied endpoints on separate DMA
domains, paired concurrent traffic, exact-device restart and independent driver
loss on both IOMMUs. Run test-network-internet and test-userspace for protocol
changes, then test-network-internet-live[-uefi] sequentially with both IOMMU vendors
and NIC_TEST_MULTI_UNIT=1 for split engines. Retain independent Internet peer
transcripts. Reference adaptation/provenance is in third_party/freebsd-net/INTERNET-PORT.md.


## VM/cache performance work

Storage modernization and the measured follow-ups are complete. Current contracts
are in `docs/vm-cache.md`, `docs/filesystem-sync.md` and `docs/nvme.md`; qualified
results and remaining performance limits are in `docs/storage-benchmark.md`.
AHCI NCQ, a userspace async-I/O API and mapped-only asynchronous admission remain
separate extensions. Preserve the validated defaults unless new evidence warrants
changing them.

Reusable operation scratch is shared by ext2 workspaces, VFS transfers and ordinary
AHCI/NVMe staging. Follow `docs/vm-cache.md`: borrowed contents are unspecified,
active tokens survive migration/trim, and uncertain device requests retain backing.
`vm.scratch_pages` bounds pooled retention; reserved writeback staging remains
independent. Bootstrap memory scaling tests cover reuse, cross-CPU return and
allocation-failure fallback. Preserve idle reclamation through `trim_heap` and the
cache-pressure worker.

`Source::range` uses inode-local layout generations. Invalidate before
layout mutation/reuse, including failed preparation, and preserve per-inode
admission. Ext2 staged metadata references are private to one Edit and its group
leases; never share them with committed readers. `vm.range_mapping=0` selects the
page fallback. See `docs/vm-cache.md` and `docs/ext2.md` for these contracts.

Read `docs/vm-cache.md` and `docs/storage-benchmark.md` before changing cache
ownership, memory pressure or block batching. `docs/filesystem-sync.md` defines
buffered ext2 structural edits, prepared canonical replacement pages, merged
completion-only writeback and per-device pressure. Full/data-only synchronization
uses per-inode physical dependency unions and per-open-description error cursors.
Never defer allocation metadata before explicit synchronization can find its
dependencies. Unknown/overflowing dependency owners and retirement
with pending ranges force full-domain closure. Completion/reclaim cannot clear
these proofs: only a successful final device fence can. Dup/fork aliases share
an error cursor; observation never repairs a poisoned medium. Run
`test-writeback-state`, live ext2/FAT32/mapped-sync tests and `test-ahci` after
changes to these contracts. Abrupt-stop persistence fixtures must synchronize
parent directories for buffered namespace edits.

The shared pipeline provides completion-driven read/write refill across
physical-cache and canonical-file adapters, with 64-page read and
128-page writeback windows independent of device command size. Bulk uses ordinary
credits; prepaid credits retain progress under allocation pressure. Never replay
accepted writes or park after a contended poll without a completion fallback.
Canonical inode pages and physical sector masks preserve sub-page ownership;
callbacks retain layout/content admission through all accepted completions.
Run test-block-pipeline, filesystem regressions and low-residency fixtures after
changing these windows or credit rules.

The implementation batches up to sixteen ext2 blocks / 64-KiB FAT writes.
Default ext2 also buffers allocation/growth, namespace and security metadata.
`Writer::defer_metadata` requires `Domain::metadata_dependencies` so
explicit file/mapped synchronization covers all allocation and metadata backing.
FAT32 structural edits and FS_SYNC=1 retain the earlier synchronous policy.
Only backends with transactional complete-block replacement may opt into
`prepare_write(..., true)`. Ext2 reserves canonical pages before publication,
including under residency pressure. Inactive reservations do not mask physical
writeback; dirty canonical bytes must precede alias activation. Cancel a failed
reservation's prefix and preserve old bytes. Only fully superseded physical
shadows may abandon their dirty version after publication. No contents lease may
span reservation/progress; compare sector layouts independently of extent grouping.
Keep full/partial replacement, failed-copy/metadata preparation, short-prefix and
shared/private mmap tests when changing these paths.

Synchronous canonical write plans retain domain/contents admission until their
accepted tickets retire. Persistent windows instead retain immutable snapshots
and layout pins between calls; see the persistent cache I/O rules below. A busy
partial submission drains its accepted prefix and retries only the unsubmitted
suffix; failures after any accepted write cannot report no-effect
EAGAIN. Completion-only cleaning compares versions, and explicit fsync must fence
even after completed pages are reclaimed. Reclaim writes only the target page and
physical neighbors. Preserve per-device child/reservation accounting, bounded
progress and round-robin selection; producer delays run outside publication/domain
leases. Relevant controls are vm.write_inflight, vm.dirty_background_percent,
vm.dirty_device_pages and vm.dirty_pause_us. Run test-block-write, cache policy/boot
regressions, the storage/power matrix and all three service profiles.

In synchronous mode new allocation bytes precede reachability metadata;
freed-in-edit blocks cannot be reused in that edit. `FS_SYNC=1` forces synchronous diagnostics; open-time
O_SYNC/O_DSYNC are retained across F_SETFL. Preserve privilege-bit removal in live
state before replacement data, and invalidate FAT chain hints on every relevant
mutation. Internal range contents locks use increasing page order; public leases
must not nest. Drain speculative work before media-view retirement, and never synchronize while holding a publication gate.
Do not introduce an independently writable physical/inode alias. `benchmark-storage`
uses disposable images and 9950X affinity; run it sequentially without builds or
stress, select `STORAGE_BENCH_TRANSPORT=nvme` for NVMe, and retain compact results
and hashes after verifying and retiring large generated fixtures.
`STORAGE_BENCH_STREAMS` runs barrier-started independent files at a fixed total
`STORAGE_BENCH_LARGE`; vCPU/helper pin overrides select same/split LLC placement.
See `docs/storage-benchmark.md` for workload boundaries and measured limits.


Regular-file caching uses canonical inode/page residency and 512-byte physical
ownership masks; the index groups physical pages while retaining disjoint subpage owners. Inactive
reservations reject overlap but never mask physical writeback.
Read `docs/vm-cache.md` before changing those transitions. ext2 rejects blocks
smaller than the logical device sector size (512e remains supported). File domain
exclusion precedes VM topology/backend I/O; mutation reservations precede the
domain. Never retain filesystem I/O leases across Transfer callbacks or VM locks
across backend preparation. Shared writeback revokes writable PTEs before taking
its snapshot. Preserve fork retirement retries, reverse-map quotas, private COW,
EOF SIGBUS, partial-tail handling and deferred final File release. Failed fills
also retain indexed references and must retire during Source destruction.
`test-ext2-write[-uefi]` and `test-fat32-write[-uefi]` include file mmap, pressure
and concurrent writeback/truncate/fork coverage; NVMe variants reuse these tests.
`EXT2_BLOCK_BYTES=1024|2048|4096` selects ext2 geometry. Run the full host suite,
required/AUTO/masked service profiles and sequential storage/power regressions.


The cache grows descriptors in stable 128-entry chunks (32768-slot hard ceiling);
chunks retain bounded metadata until reboot, while frames remain reclaimable.
Resident hits/unpins use one of sixteen shards; membership transitions acquire
coordinator then affected shards (all shards for full-pool operations). Dirty accounting alone needs the coordinator and a
retained page/contents lease. Never acquire the coordinator from a shard-only path.
Cache admission grows with demand above the VM free reserve. Explicit global
and per-mount caps are diagnostic overrides. Dirty/pinned/failed backing can
defer shrink. Preserve the eight prepaid metadata slots. Metadata pruning is mount-local,
pressure-driven and try-only; detach cache-owned names/inodes before dropping final pins
outside backend locks. FAT32's bounded stable-identity ledger survives inode eviction.
Ext2 uses inode leases for parallel resident reads. Cold reads resolve layout
under the domain, release the domain for data I/O, then revalidate before
publishing canonical aliases. Writable mmap admission and retirement remain exclusive. FAT32 chain hints still require exclusive reads.
Use vm.parallel_reads and vm.domain_profile for controlled comparisons; profile
counters are observations, not admission proofs. Run test-cache-policy, full host
checks, live cache/service profiles, mmap-pressure ext2/FAT32 and power regressions.
Use test-cache-scale for the 8 GiB growth/reclaim/regrowth fixture. benchmark-compile
measures 24 CMake translation units at 1/4/12/24 jobs. test-cmake rebuilds CMake
in the guest using saved compiler packages, tests it and checks the disk offline.
benchmark-storage-linux/freebsd run the same fsbench source in disposable guests;
see docs/storage-benchmark.md for driver, persistence and measurement differences.
`vm.storage_profile=0` disables the bounded per-CPU storage profiler; nonzero
banks collect nested current-thread CPU/wall and NVMe queue/latency counters.
`STORAGE_BENCH_SYSCTL=vm.storage_profile=1 STORAGE_BENCH_PROFILE=1` selects
phase-separated diagnostics. Snapshots require stopped vCPUs; never sum nested
inclusive time or overlapping worker wall time. Keep a profiling-disabled control.
`tools/storage_profile_report.py` and `tools/storage_trace_report.py` summarize
retained evidence. NVMe uses the optimized GPR-only RAM-copy helper. Its current
large-file bottlenecks include per-call workspace/staging mappings, repeated
block-map validation and mostly serial physical-cache writeback; extra queues
alone do not remove those costs. `tools/build-storage-linux.sh` builds a disposable
checksum-pinned kernel with separate ext2/ext4 drivers; it never installs on host.
`make test-storage-crash ROOT_TRANSPORT=nvme` stops after unsynced writes and
checks synchronized baseline files before/after fsck repair. Expected unsynced
inconsistency is distinct from damage to synchronized data or physical power loss.


## Runtime tuning and executable sources

Read docs/runtime-tuning.md before adding live controls. Kernel-global writes
require unconfined effective root; service controls use existing scoped management
descriptors and retained provider incarnation. Preserve bounds, generation checks,
failed-copyout readback and operation-boundary application. Do not turn names into
ambient capabilities. Storage benchmark overrides use STORAGE_BENCH_SYSCTL.

Image::data() may be null for a nonempty leased ext2 executable. Use Image::read
outside VM/backend locks; ELF/CET parsing and fault installation must fail closed
on I/O errors. Embedded service identity still uses exact authenticated backing.
O_IMAGE descriptors retain copied snapshots. Image-source leases survive fork,
unlink and exec backing lifetime; never replace them with pathname reopen.


Ext2 regular writes use bounded operation-local sessions, inode reservations and
restartable ascending group leases. Structural edits retain exclusive lifecycle
admission. Order: write reservation, lifecycle, inode data, groups, cache domain,
publication/page locks. Shared publication credits are individually owned; never
wait for a flush while retaining a shared domain/publication lease. Physical
writeback must exclude every publisher. Superblock accounting merges reserved
deltas; packed descriptor/inode pages publish whole changed records only. Mount
failure and deferred dirty generations are shared by all sessions. Run
`test-ext2-concurrency`, indexed ext2 live mapping tests, root power tests and
required/AUTO/masked service profiles after changing these contracts.

## ext2 HTree validation reuse

Committed HTree proofs are bounded and keyed by inode/size. Structural mutation
holds exclusive lifecycle admission and invalidates the affected directory before
inode publication; unrelated file writes must preserve other proofs. Prepared
edits use private proof slots, never shared committed proofs. Read docs/ext2.md
before relaxing directory exclusion or changing inode retirement/reuse. Run
`test-ext2-index`, `test-ext2-mutation`, `test-ext2-concurrency` and indexed live
ext2 tests after changes. Host parallel-reader timings do not qualify parallel VFS
syscall throughput; the VFS cache-domain gate still serializes directory walks.

## V9 range and orphan retirement

Read docs/vm-cache.md and docs/runtime-tuning.md before changing reclamation.
Source::retire_range preserves pages outside the changed interval; callers retain
exclusive mutation/domain admission and unchanged mappings for survivors. Only
final unlinked ext2 inode destruction may abandon dirty canonical bytes. Managed
cache dirty abandonment never bypasses pins, failures, freezes or writeback gates;
ordinary truncate still preserves dirty bytes on failed metadata preparation.
Ext2 reclamation uses compact runs, a descending cursor, bounded scratch and a
scheduling checkpoint after each durable edit. fs.ext2.reclaim_blocks is sampled
once per operation (default/max 4096); never discard the retired ledger before its
fence. Run test-ext2-reclaim-large/fragmented, mutation/concurrency/index tests,
live ext2/FAT32 and service wait profiles after ownership changes. Host large-file
fixtures count fences but do not emulate their device latency.


## V10 allocation and range preparation

Read docs/ext2.md and docs/vm-cache.md before changing Source::map_range or
prepare_write. Layout proofs expire with admission; prepare only after user copy,
then publish committed backend results. Growth retires affected pages and the old
EOF tail, preserving earlier residency. Ext2 reservation windows are advisory,
mount-owned and protected by their allocation-group lease. Always revalidate the
bitmap; collisions, rollback and inode reuse do not confer storage ownership.
Keep near-full fallback, reserved-block accounting and fresh-data ordering.
fs.ext2.reservation_blocks is sampled per bounded write (0 disables data hints).
Run host mutation/concurrency/index, live ext2/FAT32, service wait profiles and
independent fsck/readback after changes. Pinned VM measurements are not native
hardware performance qualification.


## V11 dirty writeback and scoped completion

Read docs/vm-cache.md and docs/writable-filesystems.md before changing dirty queues
or fsync. Dirty list membership and two-level device/object scheduling are protected
by the cache index lock; I/O and reference release occur outside it. Parent backing
outlives child objects and selection pins. Keep own and descendant publication
credits separate. Flush captures a list tail; new pages and newer versions remain
dirty after an older fence. vm.dirty_age_ms delays background eligibility only;
pressure and explicit sync bypass it.

cache::complete validates up to sixteen ordered dependencies before I/O and stops
at the first failure. Regular ext2/FAT32 fsync completes canonical data before its
packed metadata range; it never clears the filesystem deferred generation. Do not
defer new allocation/reachability metadata without a recovery review. Directory
sync, structural edits and shutdown still drain the filesystem. Run the scoped
completion/device fairness marker via service profiles, live ext2/FAT32, root
power tests and independent persisted-byte/fsck checks after changes.


## Logical file readahead

Read `docs/vm-cache.md` before changing canonical fills or speculative I/O.
Logical jobs pin their source, carry a mapping generation and try backend/domain
admission without waiting. Active requests retain those leases through retirement;
queue cancellation is not DMA cancellation. Never evict while holding range
contents locks.

Demand warming trims beforehand; predicted windows can reclaim
clean unmapped pages before enqueueing, but workers refuse residency pressure.
The block scattered-read helper drains every accepted ticket after partial
failure and retains uncertain ownership. Run `test-block-read`, full host tests,
required/AUTO/masked service profiles, indexed 1-KiB ext2, FAT32 and writable-root
power tests after changes. Performance runs remain sequential and pinned.

### Canonical ext2 writes

Regular ext2 writes/truncate tails use WritePage/WriteBatch preparation and
publication. New aliases stay inactive until dirty bytes publish; cancellation
releases the reserved prefix. Preserve shared domain publication across independent
inodes. Never replace semantic sector-layout equality with extent-count equality.
Resident EOF validity publishes with data before the VFS inode copy. Run host
ext2 mutation/concurrency, partition ownership, live mmap pressure and 1/2/4-KiB
filesystem tests after changes; test-nvme-ext2 accepts EXT2_BLOCK_BYTES explicitly.


## Batched canonical page transitions

Read docs/vm-cache.md before changing replacement admission or range retirement.
Batch index selection must not allocate, wait on contents, or release backend
references while locked. Preserve ordered contents acquisition, all-error checks
before replacement publication, and ownership rollback on overlap. Retirement
keeps aliases until canonical invalidation succeeds; pinned-neighbor refusal must
not prevent scalar reclaim progress. Removed PTE frames remain pinned until the
batch shootdown completes. Domain retirement scratch is prepaid, not kernel-stack
storage. `vm.page_batch_pages` controls reservation/retirement granularity only.
Run live cache/userspace and partition tests, indexed 1/2/4-KiB ext2, FAT32,
low-residency storage, power/crash checks and the service wait matrix after changes.

## Persistent cache I/O

Read `docs/vm-cache.md` before changing detached cache windows. Read publication
requires current layout generation and private destination contents; cancelled
reads still drain accepted tickets. Write snapshots retain layout pins and dirty
versions; never clean a redirtied page or recycle storage before completion.
Explicit sync drains pending writes before its dirty snapshot and final fence.
The cache worker collects idle completions through bounded retained source pins.
`vm.read_ahead_windows=0` and `vm.write_ahead_windows=0` provide comparison paths;
combined pending residency remains bounded. Validate cache lifecycle tests,
indexed ext2 geometries, FAT32, power/crash recovery and sequential pinned NVMe
controls after changing these contracts. Keep preparation/collection CPU separate
when comparing storage profile counters.


## Native Realtek NIC bring-up

Read `docs/rtl8169.md` before changing the N100 NIC. The exact board/variant
passed native functional and initial performance qualification.
Native gigabit carrier, LAN/Internet HTTP, ICMP, moderation controls, persistent
file hashes, UDP fragmentation and graceful/forced restart passed. The opt-in N100_NIC_TEST fixture
waits for published IPv4 recovery status before UDP testing and preserves PID 1
on ordinary test failures; normal demo boots keep it disabled.
`make n100-network-uefi` builds the combined USB/NVMe/Realtek profile, with explicit
partition/filesystem identities. It does not deploy or select GRUB entries.
`RTL8169_DRIVER=1` enables the optional driver policy; `N100_NIC=1` remains
a build alias. Native device admission requires retained VT-d ownership.

`rtl8169-drv` shares the common signed NIC ELF/role 3 and transport, with an
explicitly broader policy 4: the whole BAR2 page includes NIC-local indirect PCI,
MSI-X, PHY and eFuse controls. This authority was approved by the user after review.
Do not describe it as a queue-only mapping. External IOMMU/IRQ isolation, whole-group
closure, live ACS checks and retained physical resource proof remain mandatory.
Native RMRR inspection must require zero NIC reservations without rejecting the
separate graphics reservation. Teardown masks alternate MSI-X as well as MSI.

`test-rtl8169-control`, `test-rtl8169-queue` and `test-rtl8169-service-policy` are
host checks, not physical qualification. The unchanged firmware notice/source hash
is under `third_party/rtl8169`; bounded PHY bytecode is interpreted in userspace.
`nic-info --stats` queries advisory counters/carrier through an inherited scope;
root-only `nic-info --moderation [RAW16]` tunes the hardware encoding, not generic
microseconds. Unknown configuration outcomes require a query before retry.
Keep physical traffic evidence separate from virtual NIC regressions, and preserve
USB keyboard/NVMe root operation during native tests.


## Native demand-paged libraries

Read docs/runtime-loader.md before changing image mappings. O_TUNIX_IMAGE keeps
copied-snapshot behavior; O_TUNIX_IMAGE_SOURCE opts into immutable inode leases.
Startup dependencies/dlopen use a read-only metadata view and atomic TU_IMAGE_MAP
reservation; never restore full-file/segment copying or replace mappings through
an unchecked fixed-address window. Complete canonical pages share cache frames,
writes use COW, and segment boundaries/BSS must hide unrelated file bytes.

Reauthorize each open before coalescing source charges by inode/UID/attachment/nosuid policy.
Retain cache/frame/source ownership through shootdown and release leases outside
VM locks. Run test-image-layout, test-sdk[-uefi], disk-exec/ext2 and required/AUTO/
masked service profiles, with LTO qualification after loader/VM changes. Image
sysctls count mapping/fill events, not unique physical memory; use independent-space
PFN checks for sharing claims and sequential, matched builds for timing evidence.


## Mapped executable-page reclaim

Read docs/runtime-loader.md and docs/vm-cache.md. File and image mappings share
cache::Object::mappings: one counted AVL membership per cache/space, 65536 region
reservations per object, and bounded 32-space revocation batches. Preserve reserve/
publish/rollback for splits and forks. Never allocate or acquire VM topology under
the membership spinlock. Revocation gate/domain admission precedes VM writers;
image faults prepare outside VM locks, then validate the cache epoch under the
short membership lock before PTE publication. Reconstructible image PTEs can leave
RAM while their VMAs/source leases remain. Complete shootdowns before returning
frame pins. Nonresident markers own no frame; preserve fork and sparse-unmap
handling. Private COW/boundary/BSS pages retain the anonymous-memory policy.
Cached futex keys temporarily pin frame and backing through unsubscription;
release frame pins before their source owners. Preserve mandatory-retirement loan
refusals. vm.image_reclaim and vm.image_reclaim_age are policy controls;
vm.reclaim_pages is a one-shot diagnostic sweep with progress reported separately.
Never hold the settings lock over cache/backend work. Run host tests, SDK pressure
execution with concurrent fork/loader activity, disk-exec's 300-space/OOM/epoch/
unmap/pin tests, both boot modes, LTO and the required/AUTO/masked service profiles.
Requalify ordinary mapped ext2/FAT32 and device regressions after registry changes;
use matched, sequential pinned startup comparisons for performance claims.


## Compressed paging

Read docs/vm-pages.md for owned-page identity, alias and resident-pin contracts,
and docs/vm-compression-validation.md for qualification and performance results.
The pager is VM-integrated; disk swap is a future tier.
Pressure compression defaults enabled with a 25%-of-managed-RAM pool ceiling.
Ordinary POSIX/SysV backing opts into paging; native service/driver transport stays
wired. Read docs/vm-pages.md before changing shared slots or resize: retain stable
Page references, validate extent generations, and pin partial boundaries before
space closure. Whole removed tokens need no decode.

V4 process paged_bytes counts
logical nonpresent aliases, not unique physical pool storage. Run host codec/store
sanitizers, test-compression-pressure, native userspace/SDK, ext2 truncate, USB,
shared-resize, required/AUTO/masked waits and LTO/UEFI profiles after changes. Keep ordinary kernel code GPR-only and workers migratable. Never
reclaim recursively from an allocator under VM/backend locks. Private wait pins
belong to Space/VA as well as their original frame, so COW cannot bypass them.
COW preparation must revalidate the exact leaf identity, not only VMA generation.


## Process interval timers

Read docs/process-limits.md#process-interval-timers before changing timer delivery.
One embedded timer per process backs alarm/setitimer/getitimer, shares the
CPU-local deadline/deferred machinery and retains Process until tree, queued and
executing ownership are quiescent. Final-task reaping cancels before resources
retire; fork starts disarmed and exec retains the timer. Expiry cannot allocate
or block. Keep Actions publication exclusion around all live disposition writes,
including exec and SA_RESETHAND. Never hold state/task spinlocks across RPC,
user copies or yields. Interruptible wait registrations permit targeted wakeups;
do not restore global futex/IRQ/terminal scans. Preserve failed-old-copy rollback,
phase-preserving periodic reload and pending-signal coalescing. Run
test-interval-timer, test-userspace, keyboard, required/AUTO/masked service,
reference-clock, UEFI and LTO tests after changing this path.

POSIX timer objects have separate monotonic and absolute UTC admission.
`SIGEV_THREAD` for timers and message queues uses prepaid process-local records.
Stamp the exec incarnation at preparation, order publication before withdrawal,
and drain old records across exec and exit. Libc owns callback code and pthread
attributes. Preserve fork reset and the receiver's exclusion from application
thread lifetime accounting.

CPU timers share one watch per target clock. Run-boundary updates follow the
accounting publication with IF clear. An initial owning-CPU snapshot closes
the registration/dispatch race. Keep clock-watch membership before object
state locking and never issue a sampling RPC under either spinlock. Thread
retirement detaches the watch before freeing scheduler backing. Retained timer
objects must not pin a retiring Task or delay exec quiescence.
`RLIMIT_CPU` shares the process CPU watch and worker. Retain the process across
claimed signal delivery, publish finite limit changes under clock membership,
and keep unrestricted processes on the existing unwatched scheduler path.
Fork inherits configured seconds against a fresh clock. Exec keeps the limit
and consumed time. Read docs/process-limits.md#process-cpu-limits for enforcement.


Wave 3 uses checksum-pinned zlib/libbz2/liblzma and GNU archive/text packages.
Keep scripts' native command dependencies in recipe closures. Build/install
children use umask 022, preserving explicit modes and strict merge collisions.
Run test-userland-tools[-uefi], explicit LTO and benchmark-userland with verified
host placement after codec/runtime changes. The fixture must run in Tunix;
Python independently decodes archives afterward. Do not run native ELF configure
probes on Linux. See docs/archive-tools.md for the reviewed/excluded profile.

SDK clients compile in hosted builtin mode, so tiny memcpy loads are inline.
Do not inherit libc/kernel -ffreestanding into the exported client flags; keep
libc/bootstrap/native-service boundaries unchanged and host include/library
isolation intact. test-sdk-tools checks tiny-copy assembly and explicit opt-out.

SDK static libc resolves its internal LTO into a native partial object before
archiving, preserving public ABI functions when hosted client optimization later
emits calls such as puts/fwrite. Never feed runtime IR into that client's dead-
code pass again. Preserve native CRT/IFUNC boundaries, TLS and section GC; shared
runtime and client LTO remain independent. Run test-sdk-tools and native SDK
static pthread/TLS/memory/Bash execution after changing this boundary. See
docs/ports.md; repeated SDK export must retain identical runtime archive bytes.

## Terminal libraries and disk shell

Read docs/terminal-userland.md for Wave 4's ncurses/Readline/bc/zsh profile and
explicit terminal/module limits. Demo includes these ports and disk-root init
prefers /usr/bin/zsh; /bin/sh and embedded recovery remain BusyBox. Missing or
refused zsh falls back to the bootstrap shell. Keep TERM=tunix and the matching
ports/ncurses/tunix.ti truthful; do not inherit unimplemented xterm capabilities.
The host tic builds package data, never a target executable on Linux.

PS/2 always publishes normalized key snapshots to input-srv, including builds
with USB_BOOT=0. USB_BOOT gates USB controllers, not input-service ownership.
The kernel owns transport/IRQ and authority; input-srv owns layout/navigation/
repeat, terminal-srv owns line processing and screen state. Preserve private
input rings, bounded report reset/overflow, process-bound terminal dispatch and
foreground admission. Do not restore a kernel ASCII keymap or pin the services.
Configuration remains mediated; ordinary eligible reads/writes use shared IPC.

Run test-terminal-tools and test-terminal-tools-uefi sequentially for disk-default
zsh, ZLE/completion/jobs, Readline history/editing, curses input/color/restoration
and bc. The fixture checks actual VGA cells or GOP glyph/color pixels, retains
JSON evidence, then deletes captures. Also run test-ps2-keys, terminal sanitizer
tests, native userspace, USB and required/AUTO/masked service profiles after input
or dispatch changes. Qualify USER_LTO=1 KERNEL_LTO=1 separately from development.

String scanf and pow/fmod have native/host differential tests (test-libc-scan,
test-libc-math). The noncryptographic PRNGs use userspace synchronization and
fork repair; cryptographic randomness remains Fortuna-backed. system() leases
process signal dispositions without holding its lock across spawn/wait. Keep
its fork gate before environment/PRNG/stdio/allocator gates. Compiler-hosted
clients still share the native libc; no independent per-port runtime or host libm.

Port install_commands are trusted host-tool argv arrays with explicit path
substitutions. Scrub inherited Make assignments, but let recipe arguments reach
recursive upstream builds; an empty MAKEOVERRIDES breaks that propagation.

## Terminal cursor

Cursor policy lives in terminal-srv's Screen/CursorBlink, with private validated
shape metadata in TU_TERMINAL_CELLS. Read docs/terminal-screen.md before changing
it. Shells default to a blinking underscore; DECSCUSR supports block/underline/bar
and steady/blinking modes. Reuse the existing owner wait cadence, repaint only
the cursor cell, and retain canonical text under VGA/GOP overlays. VGA hardware
cursor/attribute blinking stays disabled. Run test-terminal-screen,
test-display-cells and test-vim[-uefi] for actual shapes/phases and Vim transitions.

## Native Vim editor

Read docs/vim-port.md before changing the Vim recipe or its native adaptations.
Demo installs terminal Vim, runtime/help and xxd; recovery remains BusyBox.
The normal-feature profile retains Vimscript/Vim9, syntax, internal diff and
swap/persistent undo. PTY-backed :terminal and job/channel APIs are enabled;
GUI/remote-socket integrations and pathname UNIX channels remain disabled.
Keep the system vimrc under /etc/vim and TERM=tunix for the physical console.
Vim's libvterm supplies the separate xterm capabilities advertised to its PTY jobs.

configure-in-tree copies a prepared source into the private build directory;
never configure the immutable source cache or execute target generators on Linux.
Cross installation uses CROSS_COMPILING=yes and shipped help tags. Installed
Packaged Vim/xxd omit debug sections; retain unstripped build artifacts. Public errno
macros preserve the native ABI and must work in #if/#ifdef. Selected elementary
double math lives with existing musl imports and retains source hashes/licenses;
do not claim a complete libm or replace native memory/runtime dispatch.

Run test-vim and test-vim-uefi sequentially, with development and production LTO
profiles, plus test-libc-math/test-ports and native userspace/SDK/service regressions
after runtime changes. Keyboard fixtures use input-srv/terminal-srv, verify actual
VGA/GOP text/color and delete captures. Guest unpinned timings are functional
observations; performance comparisons require the usual topology/affinity gates.


## Pseudo-terminals

Read docs/pty.md before changing PTY allocation, session authority or shared
readiness. /dev/ptmx creates nonrecycled pairs under the shared boot devpts
backing; namespace clones preserve original attachment policies. Peer derivation
requires TU_RIGHT_PTY_PEER plus ioctl/data rights, never an ambient path bypass.
The kernel owns lifetime, descriptors and job control; terminal-srv's two
migratable PTY owners own line state/byte queues. No per-PTY thread or CPU pin.
Foreground transitions withdraw only that terminal's slave mappings; master
authority is independent. Preserve master offers across last-slave close so tail
output drains before EIO. Keep close_last nonblocking: invalidate admission, wake
and queue prepaid sleepable retirement.
Provider restart never retargets old descriptors. Both ends reuse common direct
terminal transport, with shared status slabs allocated on demand and kernel-owned
waiter counts. Pair admission uses Linux's `kernel.pty.max` default of 4096.
Preserve the full-fence waiter/publication handshake and do not deduplicate notifications
against stale kernel readiness samples. Common binding records allocate on demand.
VM service budgets cover live, retired and fork-inert pages. Keep failed-copyout
offers transactional. Run test-pty-status,
test-pty[-uefi], required/AUTO/masked service execution and test-busybox after
lifetime/mapping changes. ptyrun is in the shared embedded/ext2 image inventory.
Vim :terminal uses these APIs; zsh's optional PTY module remains separate port work.

Queued SCM_RIGHTS records own a VFS descriptor lease in addition to the File pin.
get_transfer/drop_transfer balance both; move the owning record into a queue,
and drop leases outside transport/table locks. Receiver installation adds its
own descriptor owner; peek retains the queued original. Operation pins still do
not delay close_last. Preserve this distinction for PTY/network endpoint lifetime.

## Native filesystem administration

Read docs/mount-filesystems.md before changing TU_MOUNT_CONTROL, fstab or df.
Mount grants are separate from TU_NAMESPACE inspect/copy/join handles. Preserve
namespace/subtree/volume attenuation, additive restrictions, mandatory CLOEXEC
and outer FD rights through delegation/SCM_RIGHTS. Recheck target ancestry inside
publication, after fallible preparation outside topology locks. Source probing is
an explicit administrative action; passive hardware queries never scan disks.
Selected partition leases share a single physical cache/epoch and aggregate
canonical-sector masks across inode domains. Raw whole-disk claims still exclude
selected volumes. Compatible attachments share one filesystem instance. Normal
unmount checks each propagated view; final backing checks include inode/VM pins.
Retained foreign directory views must keep lookup working after namespace exit;
collect managed owners only after retained_views reaches zero.

Final reclamation
and disk IO run outside topology exclusion on migratable work. Keep cache/media
claims on uncertain cleanup, but do not poison media for parser/OOM/transient
admission failures. Init and mount -a use the same fully preflighted six-field
fstab parser. Embedded init checks the admitted root offline before activation,
then checks secondary volumes in pass order. Keep the static recovery checkers
independent of disk code. Run test-boot-fsck[-uefi] and test-root-recovery[-uefi]
after changes. df observes without sync;
FAT inode counts are explicitly unavailable. Run test-fstab, test-partition-io,
test-mount-fs[-uefi] with both IOMMU vendors, host/native userspace, required/AUTO/
masked service profiles, LTO mount coverage and root/power regressions sequentially.


## Native TLS userland

Read docs/https-ports.md before changing OpenSSL/curl/Wget or the CA bundle.
OpenSSL uses a private Perl Configure build through the SDK, upstream x86
assembly/runtime CPU dispatch, native pthreads and native getentropy seeding.
Preserve AES/SHA acceleration and optional newer paths; do not select generic
crypto globally to resolve a platform issue. Shared links use function binding
without unsupported DT_SYMBOLIC or symbol versions. Installed OpenSSL DSOs omit
debug sections for image limits; keep private build symbols. Account for the
profile's missing general flock/HSTS-file persistence; never ignore lock failure
and rewrite the shared database. Certificate and hostname checks stay enabled.
Trust-store updates are pinned, reviewed source changes, not build-time refreshes.
Run test-https[-uefi] sequentially, include IPv4/IPv6 native DNS and transfers,
and use HTTPS_INTERNET=1 for explicit external/default-CA checks. `benchmark-https`
uses production LTO, two pinned guest vCPUs and helper placement appropriate for
the current host. It requires the guest's native wait qualification. Run no
concurrent builds/stress. Compare HTTPS with plain HTTP and record Linux client
versions/placement; bare-host loopback is not equivalent to an emulated-NIC VM.


## Local accounts and console login

Read docs/multi-user.md before changing user-srv, login, account files or physical
TTY ownership. Role 9 is an explicit singleton root software-provider exception,
without device/input/launch grants. Keep hashes/private canonical data out of
public metadata and login-worker inheritance. Recheck account revision at final
admission; never replay unknown mutation outcomes. UID alone does not establish
provider or login-worker authority. Ordinary name lookup reads caller-namespace
files; authentication uses the provider's private canonical snapshot.
Account and storage conversations allocate with admission. Cancel queued work
under the queue lock, and retain executing records and their proofs through
completion even after disconnect.

Keep UID rate windows tied to the stamped
invoker and expire them independently of conversation lifetime. The roster is
indexed by exact login incarnation.
Fresh normal images provision a regular admin and locked direct root login;
demo opens the TVVT desktop after graphical login with a blank root password.
`DEMO_LOGIN_POLICY=demo` selects text login. Preserve existing images/accounts. Logout retires
ordinary physical descriptions/direct mappings before the next login. Four VTs
share one terminal/input pair, with trusted Alt-F1..F4 and scheduler-managed
workers. Keep login identity distinct from POSIX SID and effective UID. Run host
account/config/home/auth tests, test-userspace, test-user-service[-uefi] and typed
test-login[-uefi], plus required/AUTO/masked service profiles after lifecycle work.
Privileged su/sudo execution and PAM ABI are follow-on work, not implemented
credential-elevation APIs.


## Scoped storage and Wave 7 utilities

Read `docs/storage-capabilities.md` before changing disk grants, layout edits or
storage-srv. The native FD API separates PROBE, raw READ/WRITE, LAYOUT,
LAYOUT_META and DELEGATE; existing outer FD rights are an independent ceiling.
Handles and table revisions never retarget a reused partition slot. Mount grants
capture the table generation and final backing admission takes the same
per-device administration gate as commit. No namespace or descriptor-table lock
may span that admission or device IO. Raw writers reuse existing backing owners,
refuse mounted overlaps, and cannot overwrite boot code or table windows.

Layout sessions stage privately without exclusive media ownership. COMMIT
validates the proposal, obtains whole-medium admission, rechecks the original,
advances the generation before effects and explicitly flushes. A consumed session
never replays. Public fsync does not silently commit staging; table-only PROBE
views cannot write or commit. Initial layouts are four primary MBR slots or
canonical GPT 1.0 with 128 entries, on 512/4096-byte sectors. Keep uncertain
backing retained after partial IO failures; no crash-atomic update is promised.

storage-srv is software-only role 10, UID/GID 8, at `/sbin/storage-srv`. Init
supplies kernel grants plus a process-bound delegated account-provider snapshot.
user-srv authorizes the actual caller using a kernel-made leaf proof stamped from
the accepted endpoint. Proofs hold values, not transport references; do not make
ordinary endpoints transferable or introduce reference cycles. Nonroot access
requires a current administrator/password decision. Issued data IO stays in
kernelspace without broker RPC. Account replacement restarts the broker; issued
descriptors retain their existing authority and lifetime. Do not pin workers.

Pinned less 710, GNU ed 1.22.5 and selected util-linux 2.42.4 install under /usr;
BusyBox recovery remains independent. Native fdisk/sfdisk/cfdisk use explicit
`tunix:diskN` broker objects and final validated commit; blkid -p may open an
explicit partition reader. Regular image paths retain upstream file behavior.
No ambient raw /dev/diskN nodes, Linux block ioctl emulation or fake flock locks.
Native table-only handles cannot erase filesystem signatures. Read
`docs/wave7-tools.md` for libc/SDK additions and the tool profile.

Run test-storage-layout, test-storage-broker-policy and test-service-signing, then
sequential test-storage-tools[-uefi] with STORAGE_TEST_TRANSPORT=ahci/nvme and
STORAGE_TEST_VENDOR=intel/amd. Include test-wave7-tools[-uefi], test-userspace,
required/AUTO/masked service profiles and LTO/non-LTO qualification after ABI or
service-lifetime changes. Fixtures use disposable image files only; N100 native
testing is deferred until requested.
