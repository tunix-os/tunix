# ext2 index and resize-layout implementation

Approved 2026-11-03. This working note stays outside Doxygen.

0. GPL-2.0-or-later for original Tunix code; preserve third-party licenses.
1. Admit/preserve resize_inode metadata, without implementing online resize.
2. Adapt pinned FreeBSD directory hashes/HTree algorithms with original notices.
3. Checked indexed lookup/readdir with cached structural validation, bounded to
   traditional two-level indexes and existing 16-MiB directories. Preserve
   duplicate-name refusal by validating hash placement and searching collision runs.
4. Indexed insert/split/conversion/unlink/rename using existing 64-page staging;
   no silent index destruction. Invalidate proof caches with staged edits.
5. Host malformed/interoperability/failure tests, AHCI/NVMe VM regressions,
   then a read-only N100 probe. Physical writes remain outside authorization.

## Qualification at completion

| Environment | Result |
| --- | --- |
| Host | Full suite, previous mutation/ACL regressions, 72 hash oracle vectors, collision traversal and nine geometry/hash profiles passed. Every mutated indexed image passed external e2fsck and reindexing. Doxygen built without warnings at this checkpoint. |
| VM | All eight indexed mutation combinations passed across AHCI/NVMe, AMD/Intel IOMMU and BIOS/UEFI. Mixed-disk root reboot and shutdown passed in both firmware modes. |
| Native N100, read-only | Tunix enumerated partition 3's linear ext2 root (inode flags 0), kept both VT-d units active and reached BusyBox over USB. It fell back to ACPI-PM after common-TSC qualification failed. |

The N100 run covered neither physical HTree traversal nor native writes. Tunix
rebooted into Linux and consumed the one-time GRUB entry. Captures and transfer
staging were removed after verification. Online resize was outside this work.

See the [ext2 contract](../docs/ext2.md) and [N100 qualification](../docs/n100-hardware.md)
for the maintained documentation.

Native payload SHA256: 4e16c1dbea7e8c7b19f35126323c068b6462d2e2ba6eb32587bff3351d3e299b.
Build/test evidence: build/ext2-index-*.log; generated fixtures under
build/tests/ext2-index-matrix. Do not commit generated data or screenshots.
