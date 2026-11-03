# Tunix developer guide

Tunix is a UNIX-like x86-64 OS written primarily in freestanding C++20. It requires
the common Zen 3 / Tiger Lake feature baseline, admitted by CPU capabilities rather
than model names. Core memory, processes, VFS and storage remain in the kernel;
terminal, input interpretation and selected device/compatibility services use
explicit userspace authority and IPC. This is not full POSIX/Linux compatibility.

## Guides by topic

Expand a topic in the HTML sidebar to browse its guides. Start here introduces
both the kernel architecture and the contracts for native applications/services.

- @subpage guide_start "Start here"
- @subpage guide_services "Services, capabilities and IPC"
- @subpage guide_processes "Processes, scheduling and memory"
- @subpage guide_storage "Filesystems and storage"
- @subpage guide_devices "Devices and firmware"
- @subpage guide_tools "Terminals, commands and observation"
- @subpage guide_validation "Hardware validation and diagnostics"
- @subpage guide_roadmap "Future work and history"
- @subpage guide_dependencies "Upstream integration"

Doxygen's file and namespace indexes link interfaces to source. Public header
comments describe ownership, units, synchronization and failure behavior; subsystem
guides explain relationships that do not fit a single declaration.

## Status and evidence

Read explicit limitations before using a mechanism. Proposed work remains clearly
labelled, notably [shared-memory resizing](vm-shared-resize-plan.md),
[physical NVMe logging](diagnostic-uefi-plan.md) and optional
[UINTR delivery](service-notifications-plan.md). [Historical notes](historical_notes.md)
record dated experiments; they do not override current source or contracts.
Generated logs and images under build directories are local evidence, not portable
fixtures. Emulator functionality, hardware qualification and performance results
are distinct claims.
