# uACPI in tunix

Vendored from [uACPI 7.0.0](https://github.com/uACPI/uACPI/tree/7.0.0), commit
`686a9a52d9ad72690406d7cada82801377d5e2fa`. `include/`, `source/` and `LICENSE`
are unmodified upstream files. The license is MIT. No network access is needed
for a tunix build. Review upstream changes and rerun the ACPI tests when updating
this pin; do not silently follow a branch.

`ACPI_NAMESPACE=1` selects the restricted **discovery-only** integration. It is
enabled by default when PCI discovery is enabled; `PCI_DISCOVERY=off` disables
it by default. AUTO boot reports namespace failure and continues without roots;
explicit discovery profiles treat that failure as fatal.
The build uses C11, freestanding kernel flags and `-mgeneral-regs-only`; the
instruction audit includes the C objects. The host adapters and policy live in
`kernel/firmware/namespace.cpp`, with resource normalization in
`kernel/firmware/root_resources.cpp`.

One internal integration point is deliberately replaced: `default_handlers.c`
is omitted from compilation, and tunix supplies
`uacpi_install_default_address_space_handlers`. It installs handlers that reject
operation-region reads and writes before mapping any device memory. The upstream
file is retained verbatim for provenance and future full-hardware integration.
This override must be reviewed against `source/uacpi.c` and
`include/uacpi/internal/opregion.h` whenever the dependency changes.

`UACPI_REDUCED_HARDWARE` compiles out events, power management and the firmware
global-lock machinery. This is a build restriction, **not** a claim that the
physical platform has ACPI hardware-reduced firmware. Discovery does not call
`uacpi_namespace_initialize`, enter ACPI mode, negotiate `_OSC`, initialize
hardware, install SCI/Notify handlers or authorize assignment. Static objects
and AML methods using ordinary namespace/buffer operations work; methods that
need operation regions are rejected. Upstream `_OS`/`_OSI` compatibility defaults
are retained, without enabling optional host-feature interfaces.

The map callback supplies private immutable table copies, including a padded
36-byte view of a validated 20-byte legacy Multiboot RSDP. This is valid only for
this restricted profile: FACS synchronization and live operation regions require
real mappings and ownership rules before the full-hardware build is enabled.

Interpreter allocations are charged against 16 MiB, each map is at most 1 MiB,
and there are at most 256 simultaneous maps. AML call depth is 64 and each loop
has a one-second timeout. Sleep requests above one second and waits that cannot
complete within the restricted profile fail discovery. These are boot safeguards,
not a sandbox or a complete total-execution-time guarantee. Firmware remains
trusted platform code. No callbacks may enter from another thread/IRQ: one boot
worker owns all interpreter state, and reset completes before copied root results
are published. See `docs/device-protection.md` for the remaining physical ACPI
and resource-ownership work.
