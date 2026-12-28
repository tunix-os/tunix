# Linux runtime qualification {#linux_qualification}

A working Linux binary needs more than an ELF flag. Inspect the files,
exercise the application under hardware shadow stacks and keep the resulting
evidence separate from permission to run. For installation and usage, see
[Confined Linux workers](linux-abi.md).

## Host prerequisites

These are optional host builds. They never install to the host or modify a
normal Tunix image. Use the project's [KVM setup](development.md) and a
CET-enabled x86-64 GNU/Linux distribution with the Debian multiarch layout.
The runtime builder takes selected installed executables and providers from
the host. Review distribution rights and the included notices before sharing
the resulting packages.

| Task | Additional inputs |
| --- | --- |
| Offline inspection | C++20, Python 3.11 or later, GNU binutils. |
| Runtime | CET-enabled GCC and Linux startup objects, GNU make, gawk, bison, patch, curl, CPython 3.13 and development headers. The private glibc source and pip wheel are pinned. |
| Tunix VM fixtures | The OpenSSL CLI, Linux static libc, zlib headers, CET-declaring Linux utilities and libraries, including libgcc and libstdc++. |
| Desktop fixtures | GTK 3 development files, Wayland development tools, D-Bus utilities, dpkg-deb, Meson, Ninja, XKB data, DMZ cursors and DejaVu Sans. The Qt packages and GdkPixbuf source are pinned. |
| Rendering | The [graphics build prerequisites](ports.md#mesa-development-packages), including the Python modules for Mesa, and a VirGL-capable QEMU installation and host render device. |

Use a consistent `BUILD_DIR`, compiler and set of runtime options for
qualification and packaging. Staging a different runtime replaces
`build/lx/root` and its manifest. Use a different build directory to preserve
multiple configurations. Do not stage two configurations concurrently.

## Offline checks

```sh
make -j32 test-lxqualify
build/lx/lxqualify inspect --json /usr/bin/echo
build/lx/lxqualify check -L /usr/lib/x86_64-linux-gnu /usr/bin/echo
```

`make -j32 lxqualify` builds just the tool. It also inspects ELF members of
wheel archives. `test-lxqualify` adds malformed input, property and missing
provider controls.

`inspect` and `check` read files without editing them, running them or invoking
their dynamic linker. Use `--scan` for disassembly hints about unwinding,
nonlocal jumps and stack switching. The absence of a hint proves nothing
about indirect branches or late loading.

- `declared` means the file advertises that feature. The JSON field
  `x86_feature_1` records the GNU feature mask, or `null` when absent.
  Bit 0 declares IBT and bit 1 declares SHSTK. IBT alone cannot satisfy
  Tunix's SHSTK check. Malformed properties fail inspection.
- `check` uses the explicit inputs and provider directories. It does not
  simulate RUNPATH, resolve every symbol or predict `dlopen` calls. Include
  optional plugins explicitly. A Python-only wheel has no ELF to qualify.
- Exit 0 means the requested checks passed. Exit 1 reports unresolved
  requirements or conflicting providers. Exit 2 indicates invalid input,
  an inspection error or bad usage.
- Reports are evidence about particular bytes. They never grant execution.
  Rebuild incompatible objects with CET support and retest the runtime.
  Editing a GNU property cannot repair an incompatible control transfer.

## Linux reference workload

Use a Linux host with the project's [KVM setup](development.md), a readable
`/boot/vmlinuz-$(uname -r)`, matching modules, static BusyBox, cpio, strace
and the distribution's CPython 3.13 under `/usr`. The fixture expects the
Debian x86-64 multiarch layout. Override `LX_LINUX_KERNEL` or `LX_PYTHON`
for other installed versions of the kernel or Python 3.13.

The first run fetches the exact wheel archives in `tests/lx/wheels.txt` and
the Linux v6.18 x86-64 syscall table. It verifies their SHA-256 digests
on every use. The guest receives a temporary initramfs, two vCPUs and 8 GiB,
with no host disks, shared folders or network. The extension workload runs
as an ordinary UID with no new privileges. After preparation,
`build/lx/lxqualify test` repeats this fixed suite.

The same C++ probe is linked with both CET bits, IBT alone and neither bit.
A constructor checks the hardware shadow-stack pointer against the kernel's
status before `main`. The fully marked control must run. An unmarked control
that sees no shadow stack exits before the workload and records
`inactive-before-main`. Those controls distinguish loader startup policy
from the behavior of an unmarked plugin in an already protected process.

| Output under `build/lx/` | Interpretation |
| --- | --- |
| `linux.json` | Tool and input fingerprints, runtime versions, startup controls, wheel ELF declarations, observed thread count and executable files mapped at the final checkpoint. |
| `syscalls.json` | A separate traced run, including calls that failed. `common` enters the shared Tunix handlers, `adapted` restricts or translates arguments, `local` has a separate Linux number and `unavailable` has no handler. |
| `linux.log` | Serial diagnostics, including the trace summary. The workloads require SHSTK active and locked on all live threads observed at the checkpoints. |

## Tunix checks

Run the following `make -j32` targets one at a time. An optional `-uefi`
suffix selects UEFI for the Tunix guest. The tests use disposable images.
Selected binaries run in guests only.

| Target | Coverage |
| --- | --- |
| `test-lx-tunix[-uefi]` | Static and dynamic ELF, library retirement, control protection, signals, pthreads, process creation, private files, IPC, network, PTYs, Python and pip. |
| `test-lx-python[-uefi]` | Adds unmodified upstream CPython suites from the pinned source release. Inspect the unittest count and skips in the serial log. |
| `test-lx-wheels[-uefi]` | Adds locked-SHSTK extension workloads, refusal before approval, digest mismatch and withdrawal. |
| `test-lx-qualification[-uefi]` | Runs the Linux reference, then Tunix wheel tests, then checks that their evidence agrees and stale reports fail. |
| `test-lx-packages[-uefi]` | Installs packages through native tpkg. Exercises versioned dependencies, invalid metadata, installed programs and removal. Add `LX_WHEELS=1` to test the installed candidate group. |
| `test-lx-desktop[-uefi]` | Exercises Wayland buffers, native session D-Bus, GTK and Qt windows through the actual Tunix compositor. |
| `test-lx-render` | Checks render permission, UEFI VirGL, the native suite's GL and GLES feature probes through Linux EGL, pixel readback and a resized Wayland surface checked at scanout. |
| `benchmark-lx[-uefi]` | Measures vDSO and syscall clocks and compares transport paths under LTO. Check the hardware wait and affinity reports before interpreting timings. |

Disk-exec reports default to `build/lx/tunix/disk-exec/results/`. Check the
serial log and the adjacent inventory and hash files. A Linux trace only
identifies observed calls. It cannot establish argument or error compatibility.

### Comparing the three execution paths

`benchmark-lx` runs the Tunix guest first, then starts a diskless Linux
guest with the same KVM CPU model, memory, topology and thread placement.
Use `SERVICE_BENCH_VCPU_CPUS` and `SERVICE_BENCH_HELPER_CPUS` to choose
disjoint placements on your [development host](development.md). Keep other
builds and VMs idle. Both guests check affinity around the measurements.

Read `build/lx/benchmark/disk-exec/results/*.comparison.json` for median
nanoseconds per operation. The adjacent timing file contains the launch,
vDSO and direct-versus-mediated measurements. Raw serial logs, QEMU
commands and thread placements accompany both sets of numbers.

| Column | How to interpret it |
| --- | --- |
| Tunix | Native control compiled from the shared workload against Tunix libc. |
| Worker | The Linux executable in the confined runtime, with its optional service adapter. Compare with Tunix to estimate the cost of changing ABI and libc. |
| Linux | The same executable bytes using the distribution's kernel and glibc. Differences include scheduler, VM and syscall entry costs. |

`relay` measures a two-thread condition-variable round trip. `socket64`
is a write and a read in one process. `pread256K` and `anon256K` read the
same warm memfd into static storage and a private anonymous mapping,
respectively. Neither measures disk throughput. Launch timing includes
the supervisor, loader, a checked pipe write and both exits.

## Unmarked extension libraries

Default admission requires SHSTK declarations on the main program,
interpreter and each mapped library. A checked Linux worker can use a
separate, narrower policy for a specific set of library bytes. Neither mode
allows a thread to disable hardware shadow stacks.

### Prepare evidence

```sh
make -j32 test-lx-qualification IOMMU_TEST_VENDOR=intel
proof=build/lx/tunix/disk-exec/results/bios-intel-exec-nic-linux.wheels.json
build/lx/lxqualify verify --json "$proof"
make -j32 lx-packages LX_WHEELS=1 LX_EVIDENCE="$proof"
```

The paired fixture exercises pinned MarkupSafe, orjson and NumPy extensions.
Only the disposable test guest issues a test approval. `verify` checks wheel
archives and retained runtime sources against local workload, binary,
checker, serial and VM records. Keep these files together. A hash detects
mixed builds. It cannot authenticate an untrusted test machine or prove
behavior on an untested path.

The wheel package requires every package supplying images in that
measurement, including optional providers. For a smaller installation,
qualify the runtime without the desktop packages. Installing extra DSOs
after qualification also changes the measurement.

### Decide locally

The administrator can authorize the reviewed execution graph for this boot.
Use `linux-run --approve SHA256` from an unconfined root process in the
boot view. Supply the reported **measurement**, not a wheel hash. A package,
a checker exit code or a manifest on disk cannot create this grant.

| Boundary | Enforcement |
| --- | --- |
| Identity | SHA-256 covers the program, interpreter and sorted library catalog, including guest names and digests of pinned executable sources. Replacing a dependency or expanding the measured catalog requires fresh review. |
| Caller | `--qualified` requires a nonzero, matching real, effective and saved user ID. The main program and interpreter still require SHSTK declarations. |
| Rights | Read-only runtime, restricted standard streams and optional private scratch. No host directory imports, PTY control, child processes, networking, desktop access or descriptor transfer. |
| Scope | The grant permits unmarked **libraries** in this worker only. It gives no permission to execute arbitrary files. Input data and interpreted scripts remain the application owner's responsibility. |
| Retirement | `linux-run --withdraw SHA256` denies further launches. An existing worker retains its original images until it retires. Reboot also clears approvals. |

As the ordinary user, make the candidate directory explicit. For example,
with the reviewed packages installed and the approval in place,

```sh
linux-run --qualified -- /usr/bin/python3.13 -I -S -B -c \
    'import sys; sys.path.insert(0, "/wheels"); import orjson; print(orjson.__version__)'
```

If the graph changes, rebuild and rerun the checks. Prefer a source rebuild
when a dependency can be made CET-aware. The regular MarkupSafe package
demonstrates this path without requiring administrator approval.
