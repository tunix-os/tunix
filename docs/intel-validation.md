# Intel return validation (2026-10-29)

Reviewed the 21 commits from `3e17260` through `aee964da54ce`, including normal
IOMMU/NIC startup, AMD-Vi and ACPI/PCI additions, AHCI and writable filesystems,
disk executable snapshots, BusyBox, controlling terminals, checked copies and
direct terminal transport. Validation uses the current production implementations
inside tunix guests, alongside the host regression suite.

Development uses both the Intel N100 and Ryzen 9 9950X; this report records the
N100 run, and [AMD validation](amd-validation.md) records the 9950X run.
The qualification host was an Intel N100 (Gracemont), four cores, one LLC, no SMT,
running Linux `7.0.0-42-generic`. Native PCID, INVPCID, WAITPKG, PKU and CET are available;
MWAITX and AVX-512 are absent. QEMU was rebuilt with two build jobs from the
unchanged pinned fork commit `91a15a774ca9` (v11.1.2 plus maintained patches).
BusyBox remains pinned at `c9da6e05d5a2`.

All VMs used two KVM vCPUs and ran sequentially, without concurrent builds.
The four service profiles pinned vCPUs to host CPUs 1/2 and helpers to 0/3,
with verified affinity before execution, at the late-helper checkpoint and after
execution. Other functional fixtures were unpinned. No throughput, latency,
power-residency or bare-metal performance claim follows from these checks.

## CPU and service evidence

The PCID/INVPCID implementation and libc hardware-wait policy have not changed
since the previous Intel revision. The newer terminal mapping retirement and
disk-backed exec paths use the existing address-space and shootdown machinery;
direct terminal waits use the qualified libc backend.

- Common-TSC, forced reference-clock/HLT, and native MONITOR/MWAIT idle tests
  passed. Active-PCID runs reported `PCID-active=2 INVPCID-tested=2`, after
  reading actual CR4 state and testing warmed translations, PTE replacement and
  acknowledged remote shootdowns. CET/PKU were enabled on both CPUs.
- Required WAITPKG passed under BIOS and OVMF, with common-TSC and CPL3
  qualification (`features=0x2 usable=0x2`). BIOS recorded 1,993 worker and 223
  dispatcher hardware attempts; OVMF recorded 1,970 and 292. Both recorded zero
  PAUSE fallback. Counters exclude the initial qualification probe.
- AUTO passed with 1,841 worker hardware attempts. The established WAITPKG
  mutex/RW acquisition PAUSE exception remains intentional; it is not a failed
  qualification. No AUTO policy change was needed.
- Masking PCID, WAITPKG and MWAITX passed the same service suite with
  `PCID-active=0 INVPCID-tested=2`, no usable hardware-wait backend and zero
  worker/dispatcher hardware attempts. PAUSE/futex fallback remained functional.
- All four service profiles also passed checked-copy boundary/COW/fork/exec/
  signal/protection tests, direct-terminal mapping/rights/foreground/CLONE_VM
  tests, terminal-service death/restart, CET enforcement, PKRU preservation and
  pthread synchronization. These are actual guest tests, not host simulations.

Principal commands, run separately and sequentially:

```sh
QEMU_BUILD_JOBS=2 make qemu-build
make -j2 test BASH=0
make -j2 test-kvm KVM_TEST_CPUS=2 BASH=0
make -j2 test-kvm-monitor KVM_TEST_CPUS=2 BASH=0
make -j2 test-service-execution SERVICE_TEST_WAIT=waitpkg \
  SERVICE_TEST_CPUS=2 USER_TEST_CPU_PM=0 \
  USER_TEST_CPU=host,migratable=off,pcid=on,waitpkg=on,mwaitx=off \
  SERVICE_TEST_VCPU_CPUS=1,2 SERVICE_TEST_HELPER_CPUS=0,3
```

Use `test-service-launch-uefi` with the same arguments for OVMF. AUTO uses
`SERVICE_TEST_WAIT=auto`; the masked profile additionally uses
`USER_TEST_CPU=host,migratable=off,pcid=off,waitpkg=off,mwaitx=off`.
Use a separate `SERVICE_TEST_AFFINITY_REPORT` for each profile to retain evidence.

## Integration evidence

The full `make test` host suite and the VM builds' GPR instruction audits passed.
The following targets passed, with BIOS and OVMF variants where indicated:

| Targets | Coverage |
| --- | --- |
| `test-device-userspace`, `test-device-userspace-uefi` | VT-d DMA permissions/isolation/invalidation, MSI isolation, remapped keyboard, live ACPI and controlled userspace DMA/IRQ services |
| `test-nic-boot`, `test-nic-boot-uefi` | Normal signed NIC startup, raw TX/RX and restart; 40 host-observed frames per run |
| `test-busybox-default`, `test-busybox-default-uefi` | Native shell, real PS/2 commands, line editing, VGA/RGB output, job control and reaping |
| `test-busybox-root`, `test-busybox-root-uefi` | Production-profile disk exec/root with VT-d, AHCI and NIC; shell mutations, persistent bytes after abrupt VM stop, clean independent `e2fsck` |
| `test-busybox-fat32` | BIOS writable FAT32 with VT-d/AHCI/NIC, independent fsck/mtools and persistent-byte verification |
| `tools/keyboard_test.py` against the BIOS/OVMF service images | Real direct reads, failed-copy input preservation, five-second reservation expiry, nested signal reads, canonical/raw input and rendered VGA/RGB pixels |

The keyboard runs reused the completed service images with `--cpus 2
--memory 512M --timeout 120 --require-vfs-tests` and explicit
`--cpu host,migratable=off,pcid=on,waitpkg=on,mwaitx=off`; OVMF added `--uefi`.
The BIOS image used AUTO and the OVMF image retained required WAITPKG.

Device/storage targets used `IOMMU_TEST_VENDOR=intel`. IOMMU translation and
interrupt routing are QEMU VT-d emulation; this does not qualify a physical
machine's firmware handoff or device provider. Native CPU instructions execute
through KVM on the N100. AMD-Vi/MWAITX evidence remains in
[AMD validation](amd-validation.md); unsupported CPU features were never fabricated.

Raw command logs, source revisions, return codes, log hashes, extracted markers
and affinity reports are under `build/intel-validation/`. Device/NIC/storage
runners also retain their serial logs, fixture readbacks and filesystem checks
under `build/device-user/results/`, `build/nic-boot/results/`,
`build/busybox-root/results/` and `build/busybox-fat32/results/`.
Generated evidence stays outside Git. No kernel or libc correction was needed
for the completed matrix.
