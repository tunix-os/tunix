# Hardware survey USB

`make -j32 hardware-survey-usb` builds
`build/hardware-survey/images/tunix-survey.img`. The output is a regular
file with a GPT, FAT32 EFI System Partition, and an ext2 results partition.
Each fresh build assigns a unique results `PARTUUID`. The builder uses a
matching host Linux kernel and module tree by default. Set
`SURVEY_LINUX_KERNEL=/path/to/bzImage` to choose another installed kernel.
Its matching modules must be available under `/lib/modules`.

The Linux entry expects x86-64 UEFI, devtmpfs, GPT, Linux's ext4 driver with
ext2 support, and USB mass storage drivers. The build uses a static Linux
BusyBox, pciutils, blkid, cpio, GRUB EFI tools, dosfstools, mtools, e2fsprogs
and sgdisk. The kernel version comes from the Linux x86 boot header.
[Linux boot protocol](https://docs.kernel.org/arch/x86/boot.html) ·
[Linux initramfs](https://docs.kernel.org/filesystems/ramfs-rootfs-initramfs.html)

Write the image to a dedicated USB stick and select that stick in the
firmware's one-time UEFI boot menu. The removable GRUB loader is unsigned,
so use the board's non-Secure-Boot path. Run **Linux hardware survey** first.
Then power the machine back on with the same firmware settings and select
**Tunix native survey**. Save the reports from partition 2 under `/surveys`.
Avoid booting with two copies of the same image attached because they share
the same partition UUID.

- **Linux** runs from initramfs. It resolves the exact results `PARTUUID`
  and checks the marker under a read-only mount before remounting writable.
  The bundle includes raw ACPI table bytes from Linux sysfs, including
  dynamic tables when exposed, plus PCI capabilities and topology, IOMMU
  groups and reservations, DMI board/firmware identifiers, CPU/cache
  topology, the memory map and the boot log. The PCI and IOMMU evidence
  reflects the running Linux kernel's setup.
- **Tunix** shows numbered boot checkpoints and the fatal band using the
  framebuffer. It records the early console transcript, native
  hardware queries, the kernel log and qualified CPL3 wait flags. The
  transcript shows ECAM windows, copied IVRS records, strict endpoint-scope
  resolution and actual DMA/IRQ remapping status. The transcript expands
  from early storage before AP startup. Set `DIAGNOSTIC_LOG_BUF_LEN=4M`
  when building an image for longer retention. The signed survey init
  checks the same marker through the unmounted partition before fsck.
  It writes only after the normal xHCI and ext2 paths admit the results
  device. Capture the last screen checkpoint if the native entry
  cannot save. Linux can collect the baseline independently.

Both successful collectors produce a fresh directory with a manifest,
`SHA256SUMS`, and a final `COMPLETE` marker, then cleanly power off.
The manifest identifies optional probes that returned partial data.
Verify the files from each report directory with `sha256sum -c SHA256SUMS`.

For an installed Linux baseline collected without rebooting, create an output
directory and run `sudo sh tools/survey_linux_collect.sh OUTPUT_DIRECTORY`.
It reads the running kernel's tables and device topology. The report
directories are owned by root with private permissions.

## Validation

`make -j32 test-hardware-survey-usb` boots both entries in separate KVM/OVMF
guests against the same copy of the image. For the test, choose a Linux
kernel with a built-in 8250 serial console. The fixture checks raw ACPI
tables, native inventory and the sealed boot transcript, then verifies
ext2 consistency and both reports' checksums using Linux tooling. It also
checks for zero disk changes when Tunix refuses IOMMU handoff and when either
entry finds a missing results marker. The built image remains ready for a
fresh run.
