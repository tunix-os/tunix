# Working on Tunix

Read [README.md](README.md), [project priorities](docs/design.md#project-priorities)
and the relevant guide and source before changing a subsystem. Source and
Makefiles determine current behavior.

## How to work

- Run commands directly on the development host from the checkout. Check
  `git status` first. Preserve unrelated edits, local submodule work and data.
  Describe substantial changes first. Ask about unresolved design decisions.
  Handle routine choices independently.
- Keep generated objects, images, logs and reports under `BUILD_DIR` (default
  `build/`). Use separate directories for different build profiles. Avoid
  wholesale cleanup. Default `make clean` also removes the local QEMU tool.
- Use the root `.clang-format` for C++ (four spaces, 100 columns, preserve
  include order). Separate preparation, publication, rollback and retirement.
  Explain invariants, ownership, ordering and hardware constants. Document
  public APIs with Doxygen, including units, caller context and failures.
- Run relevant checks and `git diff --check`. Report tests and gaps.
  Commit or push only on request. Before committing inspect staged status
  and run `git diff --cached --check`.
- Keep upstream attribution, licenses, source pins and provenance. Maintain
  `busybox/` on `tunix_1_36` and `qemu/` on `tunix_dev_patches` (11.1.2).
  Test and publish fork commits before advancing gitlinks. Never reset forks
  or replace a tested pin with a moving branch.

## Design rules

Tunix is a UNIX-like x86-64 desktop OS in freestanding C++20 and assembly.
Prioritize interactive performance, scalability, modern CPU features and
practical security. Preserve permissions, lifetime safety and truthful status.
Measure the cost of extra copies, kernel transitions, locking and flushes.

- **Discover hardware at runtime.** Never assume a board, firmware, layout,
  enumeration order, QEMU default or measured geometry in shared code. Trace
  discovery through the kernel, SDK, services and applications. Keep protocol
  constants and evidence-based, narrowly matched quirks in the owning backend.
  If assignment is unproven, preserve the current owner and report why.
  Test a second materially different layout or provider for shared interfaces.
  See [display portability](docs/display-portability-audit.md).
- **Scale with demand.** Before adding a ceiling, read the
  [capacity audit](docs/capacity-audit.md) and check Linux's equivalent,
  accounting and exhaustion behavior. Prefer discovered sizes, owner-local
  demand allocation and charged budgets. Separate fairness from capacity.
  Carry growth through IDs, ABI, observers and retirement. Test pressure,
  failure and reclamation. A local array does not define a protocol.
- **Preserve the hybrid split.** Processes, VM, VFS, filesystems, page cache
  and block I/O stay in kernelspace. Kernel checks establish authority.
  Prefer direct shared-memory exchanges for steady-state service traffic.
  Core subsystems live in `/sbin/*-srv`, device drivers in
  `/usr/libexec/drivers/*-drv` and ordinary ports under `/usr`. Daemon names
  conventionally end in `d`. Keep role IDs independent of program names.
  UID/GID ranges are 0–99 for core, 100–999 for system services and groups,
  and 1000+ for login accounts and groups.
- **Keep authority scoped.** Authentication alone grants no permissions.
  Check actual caller, rights, namespace, process incarnation and provider
  generation. Old handles cannot retarget replacements. Preserve revocation,
  inert fork mappings, exec boundaries and mediated fallback. A timeout does
  not prove retirement. Never replay a mutation with unknown outcome.
- **Preserve execution contracts.** Admit the Zen 3 / Tiger Lake common
  baseline by CPUID features. Gate optional extensions. Keep ordinary kernel
  and IRQ code GPR-only, with explicit SIMD paths and full state preservation.
  Preserve CET shadow stacks, KPTI, SMEP/SMAP, validated return frames and
  bootstrap-safe CPU detection. Boot objects need constant initialization.
- **Respect ownership across waits.** Lock order for futex waits is bucket →
  wait queue → thread → run queue. Never hold locks across a context switch
  or queue an active stack. No blocking or allocation in hard IRQs or deferred
  callbacks. No ordinary locks in NMI/IST paths. Drop caller locks before
  synchronous RPCs. Keep blocking work in thread context.
- **Protect memory and files.** Use checked user copies. Hold VM topology →
  page domain → frame bucket in that order. Retain no aliases past their
  leases. Wait for TLB acknowledgments before frame reuse. Release descriptor
  and namespace locks before backend I/O or service calls. Preserve canonical
  cache ownership, buffered writes and explicit sync semantics. Use
  Linux as the filesystem reference. Avoid stronger per-edit durability by default.

## Build and run

Check CPU features, topology and `/dev/kvm` before choosing profiles.
On the Ryzen 9950X use `make -j32` for **all** builds, including tests. Use
24 vCPUs and 24 jobs for native compilation inside that guest. Adjust parallelism
on other hosts. See [development](docs/development.md) for setup and images.

| Task | Command or rule |
| --- | --- |
| Fresh checkout | Follow README prerequisites. Initialize pinned submodules, then `make -j32 qemu-build QEMU_BUILD_JOBS=32` and `make -j32 check-tools` on the 9950X. |
| Build | `make -j32`, `make help`. See `mk/`, `tests/` and `tools/`. |
| Boot | `make -j32 run` (BIOS), `run-uefi`, `run-headless` or `debug`. GRUB/Multiboot2 loads both. Preserve visible output and serial diagnostics. |
| Desktop | **`make -j32 demo` recreates the ext4 root on every launch**, including a custom `DEMO_ROOT_IMAGE`. Use a disposable path. Log in as `root` with a blank password. Add `QEMU_GPU_OUTPUTS=1920x1080,1280x800` for two monitors. |
| Persistent root | Use `make -j32 run ROOT_DISK=1 ROOT_IMAGE=/path/to/root.img` with a prepared image. Preserve existing installations and accounts. |
| Packages | `make -j32 ports-plan` explains reuse against an existing SDK. Add `TPKG_BINARY_ONLY=1` to fail on misses. Preserve cached archives and saved native products. Avoid bootstrapping GCC for routine builds. |
| Build profiles | `USER_LTO` and `KERNEL_LTO` independently accept auto/0/1. Development defaults off, demo and production benchmarks on. Read [LTO](docs/build-lto.md) before changing compiler or link boundaries. |

## Validation

Run VM tests **sequentially**, one target per invocation, on disposable disks.
`[-uefi]` means run both the base and UEFI targets.

- For broad kernel changes run `test`, `check-gpr`, `disk`, `smoke` and
  `test-uefi`. Exercise self-test and production builds separately
  (`SELF_TESTS=0 SCHED_DEBUG=0`). Include `test-platform`, `test-baseline`,
  `test-faults`, `test-interrupts`, `test-cet`, `test-xstate` as applicable.
  `test-queued-spinlock` is opt-in host stress. Keep it separate from VMs.
- Architecture, runtime, synchronization and service lifetime changes need
  `test-userspace` and `test-service-execution` with required hardware, AUTO
  and explicitly masked fallback. Use two guest CPUs. Verify common TSC,
  CPL3 qualification and worker/dispatcher hardware attempts with zero PAUSE
  fallbacks in required runs. Keep separate affinity reports per profile.
- Interactive and performance VMs use the pinned QEMU fork, KVM,
  `host,migratable=off` and qualified native waits. No silent TCG or software
  wait fallback. Use at least 8 GiB for representative guests. Reserve smaller
  sizes for pressure tests. Keep benchmarks isolated from builds and stress.
  Match LTO, topology and workload. Verify placement and retain raw results.
- Keep ordinary services, drivers and workers scheduler-managed. Distinguish
  CPU-local and scoped BSP operations from benchmark-only affinity. Recheck
  topology before using these known **host** placements.

| Host | Required service settings | Two-vCPU benchmark placements and helpers |
| --- | --- | --- |
| [9950X](docs/amd-validation.md) | `SERVICE_TEST_WAIT=mwaitx USER_TEST_CPU_PM=1` | Same LLC 1/2, split 1/9, SMT 1/17. Helpers 0,8,16,24. |
| [N100](docs/intel-validation.md) | `SERVICE_TEST_WAIT=waitpkg USER_TEST_CPU_PM=0` | vCPUs 1/2, helpers 0,3. |

Use `SERVICE_TEST_WAIT=auto` for AUTO. For the masked run also set
`USER_TEST_CPU_PM=0 USER_TEST_CPU=host,migratable=off,mwaitx=off,waitpkg=off`.
Follow the host guide for additional masks. CPUID alone cannot qualify a wait
backend. Emulator results cannot qualify physical hardware.

## Task index

See [guides](docs/index.md). Guide paths are relative to `docs/`.

### Kernel and runtime

- **Boot and x86** — `kernel/main.cpp`, `kernel/arch/x86_64/`, `x86-execution.md`,
  `fast-clock.md`, `synchronization.md`. Run `test-kvm`, `test-clock-page`,
  `test-qemu-mwaitx` and `test-mwaitx` where supported. Check forced reference
  time and migration. Audit generated native code after LTO.
- **Scheduling and processes** — `kernel/proc/`, `scheduler-model.md`,
  `scheduler-interactive.md`, `thread-affinity.md`, `process-lifecycle.md`,
  `process-observation.md`, `process-limits.md`. CPU-local EEVDF is the default.
  Keep FIFO and shared-LLC comparisons explicit. For workload changes run
  `test-fair-hierarchy`, `test-process-info[-uefi]`, `test-userspace` and
  the Geany replay in `desktop-performance-plan.md`.
- **VM and loaders** — `kernel/mm/`, `userspace/ldso/`, `process-address-space.md`,
  `vm-pages.md`, `vm-compression-validation.md`, `runtime-loader.md`, `disk-exec.md`.
  Cover COW, executable backing lifetime, reclaim and rollback. Use
  `test-disk-exec`, `test-loader-registry`, `test-loader-protection`, `test-loader-ifunc`.
- **IPC and libc** — `include/tunix/`, `kernel/ipc/`, `userspace/libc/`,
  `ipc.md`, `shared-memory.md`, `checked-copy.md`, `pthread-runtime.md`,
  `libc-runtime.md`, `libc-primitives.md`. Test pathname IPC with
  `test-unix-sockets[-uefi]`. Use `test-shared-resize`, `test-sync`,
  `test-pthreads` for related work. Document supported POSIX subsets honestly.

### Storage and hardware

- **VFS and storage** — `kernel/fs/`, `kernel/block/`, `vfs.md`, `mount-namespaces.md`,
  `vm-cache.md`, `filesystem-sync.md`, `ext4.md`, `ext2.md`, `fat32.md`, `nvme.md`,
  `writable-filesystems.md`. Run relevant host mutation, concurrency and cache
  tests plus live writes, remount and clean filesystem checks. Include 1/2/4 KiB
  ext2/ext4 where supported. Run `test-ext4-recovery`, `test-ext4-linux`,
  `test-ext4-root[-uefi]` and `test-ext4-pressure` for journal changes. See `storage-benchmark.md` for performance work.
- **Disk administration and shutdown** — `storage-capabilities.md`,
  `mount-filesystems.md`, `power.md`. Use `test-storage-layout`,
  `test-storage-broker-policy`, `test-storage-tools[-uefi]` with AHCI and NVMe.
  Stop daemons, TERM/KILL user processes, retire services and drivers, then
  flush storage before ACPI. Run `test-power[-uefi]`, `test-power-unsupported`,
  `test-power-root[-uefi]` for power changes.
- **Firmware and device grants** — `kernel/firmware/`, `kernel/pci/`,
  `kernel/iommu/`, `hardware-discovery.md`, `acpi-pci-runtime.md`,
  `device-protection.md`, `device-contract.md`, `hardware-delegation.md`.
  Require whole-group ownership. Retain backing on uncertain DMA or IRQ
  retirement. Test both `IOMMU_TEST_VENDOR=amd` and `intel` with
  `test-iommu-boot[-uefi]`, device and refusal fixtures.
- **USB** — `usb.md`. Kernel xHCI owns DMA and IRQs. `input-srv` decodes HID.
  Demo defaults to an absolute tablet on one monitor and a relative mouse
  on multiple monitors. Override with `QEMU_USB_POINTER=usb-mouse` or `usb-tablet`.
  Run `test-usb-runtime[-uefi]`, `test-usb-keyboard[-uefi]`, `test-usb-shell[-uefi]`
  and `test-usb-storage-uefi` as applicable under both IOMMUs. Include hubs,
  mixed PS/2, high-speed storage and unplug/replug.
- **Physical work** — `hardware-survey-usb.md`, `diagnostic-uefi.md`,
  `n100-hardware.md`, `n100-handoff-work.md`. Confirm host and device identity.
  Build targets do not authorize deployment. Verify partition markers before
  writes. N100 lacks serial debug. Transcribe and verify Linkr captures, then
  remove them and obsolete staging. Use `test-hardware-survey-usb` and
  `test-live-usb` for their respective images.

### Services, desktop and packages

- **Service authority** — `userspace/init/`, `userspace/services/`,
  `userspace/drivers/`, `service-identity.md`, `capability-profiles.md`,
  `multi-user.md`, `observation-compatibility.md`. Preserve signed role
  ceilings and exact driver API matching. Run `test-service-signing`,
  `test-disk-drivers`, `test-user-service[-uefi]`, `test-login[-uefi]`.
- **Devices** — `device-management.md`. Keep devfs metadata separate from
  hardware grants. Run `test-device-manager[-uefi]` with both IOMMUs.
- **Service transport** — `service-dispatch.md`, `service-events.md`,
  `service-dependencies.md`, `service-execution.md`. Keep direct I/O free of
  per-request kernel bookkeeping. Test cancellation, restart and stale peers
  with `test-service-state`, `test-service-dispatch`, `test-service-stream[-uefi]`.
- **Networking** — `nic.md`, `network-runtime.md`, `network-direct.md`,
  `network-configuration.md` and the protocol guides. Preserve per-provider
  ownership and separate NIC domains. Run `test-network-nic-queue` and its
  `-tsan` variant, `test-nic-multi[-uefi]`, `test-network-internet-live[-uefi]`
  and independent peer tests. See `network-benchmark.md` and `rtl8169.md`.
- **Terminal** — `kernel/tty/`, `terminal-direct.md`, `job-control.md`, `pty.md`,
  `terminal-screen.md`, `tvvtt.md`. Test keyboard, PTY and job control.
- **Display** — `display-contract.md`, `display-driver-plan.md`,
  `graphics-render-plan.md`, `intel-display-reference.md`. Verify per-output
  leases, padded rows, delayed release, hotplug and VT recovery. Run
  `test-display-portability`, `test-display-multiple-uefi` and `test-wayland-login`.
- **TVVT desktop** — `tvvt-wc` in `userspace/programs/desktop/` owns window
  management. `userspace/programs/compositor/` builds the Big Terminal
  (`tvvtt`) and base compositor (`twc`). See `tvvt.md`, `tvvt-controls.md`,
  `tvvt-session.md` and `tvvt-validation.md`. Keep panel control private and
  capture grants revocable. `display-srv` guards the seat during lock.
  The trusted greeter authenticates through `user-srv`.
  Run `test-tvvt-desktop` and `test-tvvt-native TVVT_NATIVE_PANEL=waybar`.
  For affected paths run `test-tvvt-hotplug`, `test-tvvt-guard TVVT_EXTENDED=1`,
  `test-tvvt-capture` and `test-tvvt-upgrade TVVT_UPGRADE_FROM=DIR`.
  Cover both IOMMUs, Pixman and EGL. Use `benchmark-tvvt-wc` to measure
  key delivery, visible updates and frame pacing separately.
- **D-Bus** — `unix-direct.md`, `desktop-bus.md`, `dbus-validation.md`.
  Run `test-dbus[-uefi]`, `test-dbus-desktop` and `benchmark-dbus`.
- **Qt and Quickshell** — `qt6.md`, `tvvt-shell.md`. Run `test-qt6` and
  `test-quickshell` with `QT6_RENDERER=pixman` and `egl`. Use
  `test-tvvt-native TVVT_NATIVE_PANEL=quickshell` and `benchmark-tvvt-shell`
  for the default panel. Waybar is optional. Preserve the interpreter
  when one-way JIT publication is unavailable.
- **Ports and SDK** — `ports/`, `tools/`, `userspace/tools/tpkg/`, `ports.md`,
  `tpkg.md`, `native-toolchain.md`, `libc-portability.md`. Never run target
  programs as host probes. Separate archive integrity, build provenance and
  consumer compatibility. Bump `abi_revision` for breaks invisible to ELF.
  Keep `tools/tpkg-target.json` synchronized with incompatible platform changes.
  Run `test-ports`, `test-sdk-tools`, `test-sdk[-uefi]` and `test-tpkg-tools[-uefi]`
  for affected contracts. Compiler/runtime changes also need `test-lto-toolchain`,
  loader, shell, service and root coverage with and without LTO.

## Maintaining guidance

Keep this file under 16 KiB for Codex. Update shared rules and commands here.
Put procedures and contracts in guides, results in validation reports and open
work in plans. For documentation changes follow `docs/development.md`,
run `make -j32 docs`, inspect warnings and verify navigation. Give each new page one
parent under `docs/guides/`. For comment-only edits verify unchanged code tokens.
