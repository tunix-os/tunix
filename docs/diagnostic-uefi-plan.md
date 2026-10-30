# Diagnostic UEFI image and NVMe logging plan

Proposed on 2026-10-30. This is future implementation work, not a claim of
physical NVMe support or authorization to modify the host's partitions.

The screenshot-first [physical preflight profile](diagnostic-uefi.md) now
provides a diagnostic UEFI target without disk logging. Its deployment plan uses
a one-time Linux GRUB entry with a payload on the existing ESP or `TUNIX` ext2
partition. The NVMe driver, physical storage handoff and log persistence below
remain separate future work and are not prerequisites for that first boot.

Build a self-contained UEFI image containing GRUB, tunix and an embedded
diagnostic program. Boot it on the N100, run bounded discovery and firmware
checks without keyboard input, and save results to an explicitly selected FAT32
partition on its NVMe drive. Retain the existing BIOS, Q35, OVMF and AHCI paths;
the new support is additive and uses generic firmware/capability discovery.

GRUB continues to load tunix through Multiboot2. A direct EFI kernel entry point
is unnecessary. Once GRUB exits UEFI boot services, tunix needs its own storage
driver; firmware disk services are no longer available.

## Implementation stages

1. **Minimal kernel NVMe driver.** Integrate with the existing block layer.
   Initially support one controller, one namespace, bounded admin/I/O queues,
   Identify, reads, writes, Flush and checked timeouts. Begin with polling;
   interrupts and multiple queues can follow. Validate against QEMU NVMe under
   BIOS and OVMF before attempting physical storage access. Keep test VMs at two
   vCPUs and run them sequentially.

2. **Physical controller handoff.** Add checked shutdown/reset, DMA queue
   allocation and VT-d integration through the existing ownership contracts.
   Controller reset or clearing bus mastering alone is not proof of complete
   firmware/device handoff. Resolve the N100's shared IOMMU ownership obligations
   before activation; NVMe initialization must not bypass those gates. Preserve
   backing and stop on uncertain DMA retirement.

3. **Read-only disk qualification.** Identify the physical controller and
   namespace, parse GPT, locate the intended FAT32 partition and validate its
   filesystem. Do not enable writes until these checks and ownership admission
   pass. Never choose a destination merely because it is the first FAT32 volume.

4. **Bounded diagnostic logging.** Buffer boot, memory, CPU/clock, ACPI, PCI and
   IOMMU results in RAM, then save through the existing FAT32 implementation.
   Restrict writes to an explicitly selected diagnostic destination and bound
   both memory and disk usage. Flush successful output before reporting it saved;
   report failures on the console without implying persistence.

5. **Automatic diagnostic image.** Run a defined, bounded test sequence without
   requiring keyboard input. Display progress and the final result, flush logs,
   and halt. Discovery and diagnostics do not authorize arbitrary device grants
   or destructive controller tests.

## Storage destination

Recommend a dedicated FAT32 diagnostic partition rather than the Linux EFI
System Partition. A preallocated log file would reduce filesystem metadata
changes and establish a strict storage bound. Partition selection, file layout
and provisioning remain to be specified before physical writes. Creating or
repartitioning a host disk is not part of this planning note.

## Early failure coverage

Failures before NVMe becomes usable cannot save results through NVMe. Preserve
framebuffer and COM1 output, and retain early records in the bounded RAM buffer
for later persistence when storage is ready. Disk logging supplements early
diagnostics; it does not replace them. Physical UART accessibility remains to be
verified.

The first implementation step is minimal NVMe support in QEMU. Physical AML,
controller handoff and IOMMU qualification remain separate evidence requirements;
successful emulator tests do not establish native-device safety.

See [block/storage contracts](storage.md), [device protection](device-protection.md)
and [device lifecycle contracts](device-contract.md) before implementation.
