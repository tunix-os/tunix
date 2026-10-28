# Writable filesystem implementation record

Status: **Steps 5–9 complete for the approved bounded virtual-provider profile.**
This checkpoint extends 83c6ba4 with the completed writable-filesystem work.
See docs/writable-filesystems.md and docs/filesystem-plan.md for current contracts
and intentionally deferred work.

Implemented: exclusive writable media/cache epochs; ext2 sparse allocation,
namespace/data/metadata syscalls and ownership; native access/default ACL mutation,
inheritance and shared-xattr COW; privileged exec with immutable image leases,
secure dependencies/credentials/FD commit and inherited no_new_privs; writable
FAT32 with stable open-inode identity and native tables/names; bounded synchronous
edits plus background writeback; clean busy-unmount; RTC-backed realtime; optional
separate ext2 root, devfs and embedded recovery; image preservation/check/repair.

Validation completed:

- make test and ext2/FAT mutation sanitizer/standard-tool checks, including FAT
  512/4096-byte sectors and active/mirrored tables. Independent e2fsck/fsck.fat,
  mtools and debugfs checks preserve unknown attrs and verify persisted data.
- build/filesystems-final/matrix.json: 16 production + 12 debug VM cases, all
  successful, across AMD-Vi/VT-d and BIOS/OVMF. Seven build steps also succeeded.
- regressions.json: read-only FAT/ext2/disk exec; 32 AHCI normal/partition/error/
  timeout/fault profiles; nosuid/privileged fork-inherited no_new_privs; four
  recovery cycles (dirty refusal, unchanged bytes, offline repair, second boot);
  four-CPU userspace; Bash/UEFI/keyboard; pinned MWAITX/AUTO/masked services.
- last-checks.json: final FAT namespace races, explicit open-FD/image busy-unmount,
  privileged tests, four single-data-disk Bash/PS2 persistence cases, final host
  suite and whitespace check. All successful.
- Required MWAITX: 1652 worker + 219 dispatcher hardware attempts, zero PAUSE.
  AUTO: 1562 + 207 hardware attempts, zero PAUSE. Masked: zero hardware attempts.
  Verified affinity JSON is retained alongside logs (vCPUs 1/2; helpers 0/8/16/24).
- Header/code GPR audits and linked global-constructor rejection passed in builds.

No VMs or test runners should remain running. No QEMU submodule changes. Tests
used disposable files; the default persistent root image was not reset. Sources,
commands, image hashes, serial, fsck and affinity evidence remain under BUILD_DIR.
No physical hardware or performance qualification is claimed.
