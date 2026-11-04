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

Completed steps 0-5. Full host tests, old mutation/ACL regressions, 72 hash
oracle vectors, collision traversal, and nine geometry/hash profiles passed.
Every mutated indexed image passed external e2fsck and reindexing. Eight indexed
AHCI/NVMe x AMD/Intel IOMMU x BIOS/UEFI mutation runs passed, as did mixed-disk
root reboot/shutdown in both firmware modes. Doxygen builds without warnings.

The native read-only N100 probe accepted partition 3 and enumerated its ext2
root; the root is linear (inode flags 0), so physical HTree traversal is not
claimed. Both VT-d units remained active and USB reached BusyBox. Common-TSC
qualification failed this boot and ACPI-PM was used; no new timing qualification
is claimed. Native writes and online filesystem resizing remain out of scope.
Tunix reboot returned to Linux; the one-time GRUB entry was consumed. Captures
and transfer staging were removed after verification.
Normal contracts are consolidated in docs/ext2.md, and native evidence in
docs/n100-hardware.md. This note is only the implementation checkpoint.

Native payload SHA256: 4e16c1dbea7e8c7b19f35126323c068b6462d2e2ba6eb32587bff3351d3e299b.
Build/test evidence: build/ext2-index-*.log; generated fixtures under
build/tests/ext2-index-matrix. Do not commit generated data or screenshots.
