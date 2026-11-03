# Physical diagnostic disk logging

This is remaining work, separate from the implemented [NVMe backend](nvme.md)
and screenshot-first [UEFI diagnostic profile](diagnostic-uefi.md). It does not
authorize writes to the development machine's partitions.

Reuse the kernel block/cache/FAT32 stack to save bounded diagnostic results to
an explicitly selected destination. GRUB still loads the kernel through
Multiboot2; no direct EFI kernel entry or firmware disk-service dependency is
needed. Native qualification status belongs in [the N100 report](n100-hardware.md).

## Remaining requirements

1. Qualify native read access and select a dedicated write-test destination before
   enabling physical mutations. Controller readiness or emulator tests alone do
   not establish native I/O or persistence. Retain whole-platform ownership and
   VT-d protection; never infer permission from partition order or type.
2. Specify and provision a bounded diagnostic destination. Prefer a dedicated
   FAT32 partition and a preallocated log file over the Linux EFI System
   Partition. Selection, layout and provisioning need review; repartitioning the
   host is outside this task.
3. Save bounded RAM logs through the existing filesystem API, flush successful
   output before reporting persistence, and report failures on screen. Integrate
   this into the noninteractive diagnostic profile with explicit progress and
   final status. Do not duplicate controller or queue implementations.

Failures before storage becomes usable still require framebuffer capture. The
N100/Linkr setup has no usable UART channel. Disk logging supplements the retained
RAM log and screen diagnostics; it cannot replace them.
