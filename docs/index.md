# Tunix developer guide

Tunix is a UNIX-like x86-64 desktop OS written primarily in freestanding C++20. Memory management, processes, VFS and storage run in the kernel. Services handle terminal input, networking and selected devices through explicit capabilities and IPC. CPU admission checks the common Zen 3 / Tiger Lake feature set.

## Guides by topic

For a first build, open **Start here**. For a design change, consult the [ownership map](architecture-overview.md) and [project priorities](design.md#project-priorities). The subsystem guides below describe the implemented interfaces and their limits.

- @subpage guide_start "Start here"
- @subpage guide_services "Services, capabilities and IPC"
- @subpage guide_processes "Processes, scheduling and memory"
- @subpage guide_storage "Filesystems and storage"
- @subpage guide_devices "Devices and firmware"
- @subpage guide_tools "Terminals, commands and observation"
- @subpage guide_desktop "Graphics and TVVT"
- @subpage guide_validation "Hardware validation and diagnostics"
- @subpage guide_roadmap "Future work and history"
- @subpage guide_dependencies "Upstream integration"

Doxygen's file and namespace indexes link interfaces to source. Public header
comments describe ownership, units, synchronization and failure behavior; subsystem
guides explain relationships that do not fit a single declaration.

## Status and evidence

Read explicit limitations before using a mechanism. Proposed work remains clearly
labelled, notably [diagnostic-profile logging integration](diagnostic-uefi-plan.md) and optional
[UINTR delivery](service-notifications-plan.md). [Historical notes](historical_notes.md)
record dated experiments; they do not override current source or contracts.
Generated logs and images under build directories are local evidence, not portable
fixtures. Emulator functionality, hardware qualification and performance results
are distinct claims.
