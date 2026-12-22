# Tunix developer guide

Tunix is a UNIX-like x86-64 desktop OS written primarily in freestanding C++20. Memory management, processes, VFS and storage run in the kernel. Services handle terminal input, networking and selected devices through explicit capabilities and IPC. CPU admission checks the common Zen 3 / Tiger Lake feature set.

## Find a starting point

| Goal | Read first |
| --- | --- |
| Boot a desktop or prepare a persistent disk | [Quick start](../README.md), [build profiles and live USB](development.md) |
| Use the desktop | [TVVT](tvvt.md), [keyboard shortcuts](tvvt-controls.md), [files](file-manager.md) |
| Look up a command in Tunix | Run `man tunix` for a task index, `man workload` for a command or `man 5 interfaces` for a configuration file. |
| Develop a program | [Native SDK](ports.md), [libc interfaces](libc-portability.md), [packages](tpkg.md) |
| Change a subsystem | [Ownership map](architecture-overview.md), [design priorities](design.md#project-priorities), [testing](development.md#validation-discipline) |

See [installed software and recovery tools](userland-waves.md) for the differences between the disk and embedded environments.

## Guides by topic

- @subpage guide_start "Start here"
- @subpage guide_services "Services, capabilities and IPC"
- @subpage guide_processes "Processes, scheduling and memory"
- @subpage guide_storage "Filesystems and storage"
- @subpage guide_devices "Devices and firmware"
- @subpage guide_tools "Terminals, commands and observation"
- @subpage guide_desktop "Graphics and TVVT"
- @subpage guide_validation "Testing and diagnostics"
- @subpage guide_roadmap "Design reviews and extensions"
- @subpage guide_dependencies "Upstream integration"

Doxygen's file and namespace indexes link interfaces to source. Public header
comments describe ownership, units, synchronization and failure behavior; subsystem
guides explain relationships that do not fit a single declaration.
