# uACPI in tunix

Vendored from [uACPI 7.0.0](https://github.com/uACPI/uACPI/tree/7.0.0), commit
`686a9a52d9ad72690406d7cada82801377d5e2fa`. `include/`, `source/` and `LICENSE`
retain upstream licensing. Two local integration patches are described below.
The license is MIT. No network access is needed for a tunix build. Review upstream changes and rerun the ACPI tests when updating
this pin; do not silently follow a branch.

`ACPI_NAMESPACE` defaults on with PCI discovery. `ACPI_RUNTIME` defaults to the namespace setting, and `ACPI_HARDWARE` to the runtime setting.

| Build profile | Interpreter and hardware behavior |
| --- | --- |
| Normal PCI discovery | Full initialization with a persistent interpreter. Hardware initialization failure stops the path because earlier writes may have taken effect. |
| `ACPI_RUNTIME=0` | Discovery only. AUTO boot may proceed without roots after namespace rejection. |
| `ACPI_RUNTIME=1 ACPI_HARDWARE=0` | Retains a restricted interpreter for comparison. |

The build uses C11, freestanding kernel flags and `-mgeneral-regs-only`; the
instruction audit includes the C objects. The host adapters and policy live in
`kernel/firmware/namespace.cpp`, with resource normalization in
`kernel/firmware/root_resources.cpp`.

Tunix supplies `uacpi_install_default_address_space_handlers`. Discovery installs
handlers that reject region accesses. The `ACPI_HARDWARE=1` profile uses
the unmodified upstream `default_handlers.c` for PCI namespace/bridge resolution
and ordinary regions. Per-object symbol renames route its installer through a
Tunix wrapper and its memory map callbacks through live register adapters.
`io.c` uses the same live callbacks for mapped GAS registers.

Table loader maps
remain private copies, except the validated FADT-selected FACS, which is mapped
live. DataTableRegion remains explicitly denied until a live table-view adapter
is implemented; stores must never silently modify private discovery copies.
Review these pinned integration points against `source/uacpi.c`, `source/io.c`,
`source/default_handlers.c` and `include/uacpi/internal/opregion.h` on updates.

## Discovery-only builds and table access

For discovery-only builds, `UACPI_REDUCED_HARDWARE` compiles out events, power
management and the firmware global-lock machinery. This is a build restriction, **not** a claim that the
physical platform has ACPI hardware-reduced firmware. Discovery does not call
`uacpi_namespace_initialize`, enter ACPI mode, negotiate `_OSC`, initialize
hardware, install SCI/Notify handlers or authorize assignment. Static objects
and AML methods using ordinary namespace/buffer operations work; methods that
need operation regions are rejected. Upstream `_OS`/`_OSI` compatibility defaults
are retained, without enabling optional host-feature interfaces.

The table map callback supplies private immutable copies, including a padded
36-byte view of a validated 20-byte legacy Multiboot RSDP. Runtime FACS mappings
preserve the actual physical synchronization object. Live register mappings
validate EFI cache/protection attributes, reject allocator/loader/kernel/display
aliases, and share the VM retirement path. MMIO callbacks pin bounded live-map
records with a short IRQ-safe lock around one native-width transaction. No
allocation or sleeping lock occurs in a register callback. SystemIO handles
enforce extent bounds and kernel port exclusions; CF8 transactions share the
inventory selector lock.

PCI routing uses validated MCFG, or legacy access only
when MCFG is absent. The basic PCI header remains outside firmware write access.
Hardware initialization failures retain state and stop; interpreter reset cannot
roll back completed hardware writes. Firmware and device claims share a boot-long
ownership index. System reservations and root consumers are retained; live mappings/configuration opens
cannot overlap an assigned device. The EDU laboratory supports this profile.
The variable-sized pci-testdev acquisition fixture still requires discovery-only
operation, because its complete BAR extents are unknown before probing.

Interpreter allocations are charged against 16 MiB, each map is at most 1 MiB,
and there are at most 256 simultaneous maps. AML call depth is 64 and each loop
has a one-second timeout. Sleep requests above one second and waits that cannot
complete within the restricted profile fail discovery. These are boot safeguards,
not a sandbox or a complete total-execution-time guarantee. Firmware remains
trusted platform code. Discovery-only uses one boot worker and resets the
interpreter before publishing copied roots. The `ACPI_RUNTIME=1` mode
retains it until reboot, uses atomic allocation accounting and a sleeping mapping
lock, and supports concurrent ordinary-thread evaluation through uACPI's locks.

## Deferred ACPI work

Two preallocated-work queues execute GPE and notification callbacks in separate
BSP-pinned ordinary threads. Submission is IRQ-safe and allocates nothing; workers
copy callback/context and clear queue ownership before invocation, permitting
self-requeue/free. Draining includes transitive submissions. The hardware profile
installs a BSP-affine SCI, synchronizes in-flight handlers through a BSP RPC before draining work, and retires delivery before releasing
handler context. IRQ logs use bounded preallocated worker records. Failed
discovery-only initialization resets uACPI, drains/reaps workers and verifies zero
retained interpreter bytes/maps. Hardware-profile failures instead stop with
firmware state retained. There is no live-runtime
unload or userspace AML interface. See `docs/device-protection.md` for the remaining physical ACPI
and resource-ownership work.


With `ACPI_HARDWARE=1`, full uACPI enters ACPI mode, loads the namespace,
installs SCI/global-lock machinery, and runs namespace initialization (`_INI`,
`_STA`, `_REG`). HPET identity/status observation is permitted for AML `_STA`,
but HPET writes remain kernel-owned. FACS native reads use the same bounded
live-view checker as register accesses. The fixed power-button handler reports
an event through the worker without initiating shutdown. Runtime GPE handlers are enabled after resource discovery. A root Notify handler
reports events without changing device ownership. There is no suspend/wake or
native hotplug policy. SCI storm containment masks delivery, retains state and
halts CPUs through fatal NMI; the threshold is 4,096 events per 100 ms.
`ACPI_STORM_TEST=1` is a separate four-event/60-second qualification profile.

## Local changes to upstream uACPI

Local patches, to review explicitly when updating upstream:

- `source/tables.c::split_one_block` preserves the extended PM1 block's address
  space. Upstream forced SystemIO even for a SystemMemory GAS.
- `source/registers.c::uacpi_initialize_registers` maps present fixed registers
  before SCI publication in ordinary thread context. Subsequent lookups do not
  allocate under the register spinlock. A zero SMI-command port is absent.
  Invalid/unmappable advertised registers fail initialization; there is no silent
  lazy retry in interrupt context. Discovery-only builds retain upstream behavior.

- `source/interpreter.c` returns the field-read error after reporting a vanished
  parent operation region. It must not switch on the uninitialized output type;
  GCC full LTO exposed this error path.

`make test-uacpi-registers` compiles those production implementations into an
ASan/UBSan host harness, checking memory/I/O PM1 splitting, mapping outside locks,
allocation-free runtime lookup, absent registers, error propagation and cleanup.

Tunix wraps the installed built-in SystemMemory handler at the existing install
interception point. Single-function ECAM regions delegate to the kernel PCI
callbacks, preserving configuration ownership and write policy. Other regions
retain the upstream memory handler. This adapter lives in
`kernel/firmware/acpi_memory_region.cpp`; it does not patch vendor source.
`make test-acpi-memory-region` covers routing, delegation and context lifetime.
