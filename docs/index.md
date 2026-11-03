# Tunix developer guide

Tunix is a UNIX-like x86-64 OS written primarily in freestanding C++20. It requires
the common Zen 3 / Tiger Lake feature baseline, admitted by CPU capabilities rather
than model names. Core memory, processes, VFS and storage remain in the kernel;
terminal, input interpretation and selected device/compatibility services use
explicit userspace authority and IPC. This is not full POSIX/Linux compatibility.

## Start here

- [Architecture map](architecture-overview.md): subsystem responsibilities and ownership.
- [Development workflow](development.md): builds, documentation and validation.
- [Detailed kernel design](design.md): current mechanisms and limits.
- [Native application/service author guide](native-services.md): capabilities, protocols and teardown.
- [Userspace ABI](userspace.md): supported process, libc and compatibility contracts.
- [Hybrid boundaries](userspace-kernelspace-split.md): kernel/service placement.

## Subsystem guides

| Area | Contracts and qualification |
| --- | --- |
| Scheduling and VM | [Scheduler](scheduler-plan.md), [accounting model](scheduler-model.md), [measurements](scheduler-comparison.md) |
| Filesystems | [VFS](vfs.md), [namespaces](mount-namespaces.md), [storage](storage.md), [ext2](ext2.md), [FAT32](fat32.md) |
| Processes | [Observation/accounting](process-observation.md), [runtime loader](runtime-loader.md), [job control](job-control.md) |
| Services | [IPC](ipc.md), [image identity](service-identity.md), [dispatch](service-dispatch.md), [dependencies](service-dependencies.md) |
| Devices | [Protection](device-protection.md), [platform drivers](platform-drivers.md), [USB](usb.md) |
| Observation | [Hardware inventory](hardware-observation.md), [logs](kernel-log.md), [compatibility views](observation-compatibility.md) |
| Hardware validation | [AMD](amd-validation.md), [Intel](intel-validation.md), [physical N100](n100-hardware.md) |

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
