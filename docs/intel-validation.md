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

The terminal retirement and disk-backed exec tests exercised the existing address-space and shootdown paths. The N100 service runs used the following profiles. Counts exclude the initial qualification probe.

| Service profile | Worker hardware attempts | Dispatcher hardware attempts | Observation |
| --- | ---: | ---: | --- |
| Required WAITPKG, BIOS | 1,993 | 223 | Common TSC and CPL3 qualified (`features=0x2 usable=0x2`). Zero PAUSE fallback. |
| Required WAITPKG, OVMF | 1,970 | 292 | Same qualification and zero PAUSE fallback. |
| AUTO | 1,841 | — | The policy permits PAUSE during mutex/RW acquisition. |
| PCID, WAITPKG and MWAITX masked | 0 | 0 | No usable hardware wait. PAUSE/futex fallback passed with `PCID-active=0 INVPCID-tested=2`. |

The active-PCID tests read CR4, warmed translations, replaced PTEs and checked acknowledged remote shootdowns (`PCID-active=2 INVPCID-tested=2`). Both CPUs enabled CET and PKU. Common-TSC, forced reference-clock/HLT and native MONITOR/MWAIT idle tests also passed.

All four service profiles exercised checked-copy boundary faults, COW, fork/exec, signals and protection. They also covered terminal mapping rights, foreground changes, `CLONE_VM` fallback, service death/restart, CET enforcement, PKRU preservation and pthread synchronization.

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
