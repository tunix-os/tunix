# N100 physical-platform preparation

This report records the AZW MINI S / Intel N100's physical qualification, from
its read-only survey at `36ae568` through the dated native runs below. It and the
Ryzen 9950X remain active development hosts; [Intel VM validation](intel-validation.md)
records separate KVM coverage.

Current board-specific evidence includes common-TSC/WAITPKG timing and store wake,
[active VT-d and interrupt remapping](#first-successful-native-vt-d-activation-2026-10-30),
restricted firmware scanout, persistent USB keyboard input, ACPI reboot/shutdown,
[native Realtek networking](rtl8169.md), an installed ext2 root and [4-GiB NVMe persistence after clean reboot](#canonical-cache-io-follow-up-qualification-2026-11-07).
It does not qualify arbitrary physical assignment, exhaustive SMM behavior,
power-state residency or sudden power loss. Common-TSC admission can still reject
an individual boot and select the reference clock.

The initial survey and dated checkpoints below preserve the state at each test,
including earlier refusals; they are not current missing-feature lists. Observed
addresses and device IDs inform checked platform policy, never replace discovery.

## Connection

Linux currently has `192.168.1.107` on Ethernet and `192.168.1.108` on Wi-Fi
(Linkr/Linux verified, 2026-11-09). The native Tunix profile uses `.107/24`
with gateway `192.168.1.1`. These are host addresses, not the Linkr appliance
endpoint. Recheck DHCP leases before deployment; a reservation would avoid
stale static demo addresses. Dated results below retain their original addresses.

## Collection and evidence

Collected Linux `dmesg`, PCI topology/configuration/resources, IOMMU groups,
ACPI tables and namespace identities/status, firmware memory records, the original
Linux EFI framebuffer description, Secure Boot state, CPUID and the read-only
package C-state configuration MSR. Linux is `7.0.0-42-generic`.
Used ACPICA iASL 20251212, extracted locally under BUILD_DIR, and inspected upstream
Linux v7.0 sources. No host package installation, PCI configuration write, driver
unbind/reset, device assignment, boot-entry edit, firmware setting change or reboot
was performed. No arbitrary device MMIO was probed.

Evidence is under `build/n100-hardware/`: `dmesg.txt`, `platform-log.txt`,
`lspci.txt`, `pci-tree.txt`, `pci-sysfs.json`, `pci-config.json`,
`acpi-devices.json`, `tables.json`, binary/disassembled tables, `boot-screen.json`,
`firmware-memory.json`, `cpuid.txt`, and sanitizer-built replay programs/logs.
The MSDM license table was deliberately excluded. Raw firmware and machine logs
remain generated local evidence, not source-controlled fixtures.

Linux has already initialized hardware. Its BAR assignments, ACS/ATS state,
interrupt routes, runtime memory map and IOMMU groups are observations of that
running system, not proof of the state GRUB will hand to tunix. The original EFI
framebuffer description is from Linux boot parameters, not the later i915 mode.
The runtime-map export is not a substitute for GRUB's complete EFI memory-map tag.

## Platform inventory

| Component | Observation |
| --- | --- |
| Board / firmware | AZW MINI S; AMI `MINISF003`, dated 2025-03-31; x86-64 UEFI 2.8 |
| Boot | Linux boots through EFI shim/GRUB; Secure Boot disabled, Setup Mode enabled |
| CPU | N100, family 6/model 0xbe/stepping 0; four enabled APIC IDs 0, 2, 4, 6; 39-bit physical addresses |
| Time | Invariant TSC; CPUID leaf 0x15 gives 38.4 MHz × 42/2 = 806.4 MHz; TSC deadline available |
| Firmware framebuffer | RGB/BGR bit layout R16/G8/B0, 1920×1080×32, pitch 7680, physical base `0x4000000000` (256 GiB) |
| ACPI | FADT revision 6; DSDT 530,028 bytes plus 13 static SSDTs, 700,856 AML bytes total; eight additional Linux-loaded SSDTs captured |
| Interrupts | One IOAPIC, ID 2, `0xfec00000`, GSI 0–119; IRQ0→GSI2; SCI IRQ9→GSI9 active-high/level |
| Fixed ACPI registers | PM event/control `0x1800`/`0x1804`; 24-bit PM timer `0x1808`; GPE0 `0x1860`, 32-byte block; SMI command `0xb2`, enable `0xa0` |
| EC | `\_SB.PC00.LPCB.H_EC` exists but `_STA` is zero; no ECDT. Do not probe a controller merely because an AML device exists |
| PCI root | `\_SB.PC00`, segment 0, buses 00–fe; MCFG covers 00–ff at `0xc0000000` |
| Root MMIO windows | Linux reports `0x80800000–0xbfffffff` and `0x4000000000–0x7fffffffff`, plus legacy apertures |
| PCI topology | 20 functions; three root ports lead to buses 01, 02 and 03 |
| VT-d | Two DRHDs: graphics at `0xfed90000`; include-all/default at `0xfed91000`; DMAR revision 2 |
| Firmware DMA reservation | Graphics RMRR `0x7c000000–0x807fffff` inclusive, 72 MiB, for `00:02.0` |
| Debug UART | DBGP/DBG2 advertise COM1 `0x3f8`; Linux identifies a 16550A there. Physical connector availability is unverified |

Relevant PCI functions:

| BDF | Device | Ownership implication |
| --- | --- | --- |
| `00:02.0` | Intel UHD `8086:46d1` | Preserve firmware display, stolen/reserved memory and graphics remapping obligations |
| `00:0d.0`, `00:14.0` | Intel xHCI `8086:464e`, `8086:54ed` | Include in firmware handoff accounting; USB driver implementation deferred |
| `00:14.2` | PCH shared SRAM | Shares Linux group with `00:14.0`; cannot assume per-function independence |
| `00:14.3` | Intel CNVi/AX101 | Unimplemented driver; must still have an explicit ownership/containment state |
| `00:1c.0` → `01:00.0` | Realtek RTL8168h/8111h `10ec:8168`, revision 15 | Native rtl8169-drv now supports this exact XID 541 variant |
| `00:1c.6` → `02:00.0` | Phison NVMe `1987:5015` | No AHCI controller is enumerated; existing AHCI support does not access this disk |
| `00:1d.0` → `03:00.0` | MemryX MX3 `1fe9:0100` | Include this additional accelerator in whole-platform requester accounting; no tunix provider |
| Remaining integrated functions | I2C, UART, SPI, eSPI, audio, SMBus, host bridge | Reserve firmware/chipset resources; generic BME clearing alone is not a handoff proof |

## Confirmed findings against tunix

### 1. MADT placeholders (corrected)

The MADT contains 32 local-APIC entries: four enabled CPUs and 28 disabled,
non-online-capable placeholders with APIC ID `0xff`. `acpi.cpp::processor`
previously checked duplicate IDs before distinguishing usable entries. A sanitizer-built
program calling the production `acpi::discover` on the captured table payloads
returned **duplicate firmware resource** before the fix.

For diagnosis only, a second replay removes those 28 entries from an in-memory
copy and repairs its checksum. The rest of discovery then succeeds: four CPUs,
one IOAPIC, 24 NMI records, one ECAM allocation and three DMAR records. No firmware
was changed by that diagnostic replay. The replay supplies a synthetic RSDP/XSDT
wrapper around captured non-AML table payloads; it does not test GRUB or AML.

The parser now ignores the architecturally invalid LAPIC `0xff` and x2APIC
`0xffffffff` identifiers, retaining duplicate checks for real processors and valid
online-capable entries. Synthetic regression coverage includes repeated placeholders;
the unmodified captured payloads now parse successfully with all four enabled CPUs. Linux explicitly
ignores LAPIC ID `0xff` and filters usability before registering topology:
[v7.0 ACPI boot code](https://github.com/torvalds/linux/blob/v7.0/arch/x86/kernel/acpi/boot.c).

### 2. HPET capability-based exclusion (implemented; native execution pending)

Linux reports that HPET is dysfunctional in PC10 and disables it. The host has
CPUID.5 ECX=`3`, EDX=`0x10102020` and package C-state MSR `0xe2`=`0xf4000008`.
These satisfy Linux's capability/MSR check. Tunix previously preferred HPET whenever
its counter advances at initialization; this does not establish continuity in
deep idle. This is a latent clock hazard, not a demonstrated tunix stall.

The clock now excludes HPET on native Intel CPUs when MONITOR/CPUID.5 advertise
PC10 and the package C-state limit permits it. It uses the existing ACPI PM
reference while retaining TSC qualification and deadline timers. Hypervisors
skip this native-package check; a virtual HPET is independent of host PC10.
The host register evidence matches the predicate; actual tunix execution of the
native branch still needs a physical boot.
Linux's relevant implementation is
[hpet_is_pc10_damaged](https://github.com/torvalds/linux/blob/v7.0/arch/x86/kernel/hpet.c).

### 3. DMAR parsing and VT-d translation format need extension

The captured DMAR is structurally valid and checksummed. `io_tables.cpp` retains
all three records but originally set `understood=false` because its Intel version
gate only admitted revision 1. The production scope resolver consequently reports
unsupported. A diagnostic copy with only that gate bypassed then reports
reserved, confirming the separate RMRR refusal in `scope.cpp`.

Linux boot logged these immutable capability values:

| Unit | CAP | ECAP |
| --- | --- | --- |
| Graphics | `0x01c0000c40660462` | `0x029a00f0505e` |
| Default | `0x00d2008c40660462` | `0x00f050da` |

Both advertise SAGAW=`0x4`: four-level, 48-bit adjusted guest addressing, without
the three-level 39-bit format previously required by `Engine::initialize`.
Both advertise queued invalidation, read/write drains, interrupt remapping and
extended interrupt mode. Fault-record extents fit their advertised 4-KiB apertures.
Page-table depth and the CPU's 39-bit physical-address limit are different concepts:
using four levels does not authorize DMA to nonexistent physical addresses.

The engine now prefers supported 48-bit/four-level walks, falling back to
39-bit/three-level walks, and rejects engines supporting neither. A fourth page
points to the existing bounded arena tree; attach and regrant use the same root
and context AW. Physical-address and IOVA bounds are unchanged.

The parser now accepts the existing checked structure subset in revision-2 DMAR
tables. This is compatibility with observed firmware, not a claim of a new table
layout: Intel VT-d revision 5.0 still specifies DMAR revision 1. Unknown table
revisions or record types remain non-authoritative; checksums, lengths, reserved
fields and RMRR refusal remain enforced. Tests cover revision 2, unknown records
and unknown revisions. See the [Intel specification](https://cdrdv2-public.intel.com/831418/vt-directed-io-spec.pdf),
section 8.1, and Linux
[DMAR parsing](https://github.com/torvalds/linux/blob/v7.0/drivers/iommu/intel/dmar.c).
Linux's capability definitions and page-level helpers are in
[intel/iommu.h](https://github.com/torvalds/linux/blob/v7.0/drivers/iommu/intel/iommu.h).

### 4. Discovery works; assignment remains intentionally refused

A second sanitizer-built replay feeds captured standard headers, extended-capability
headers and ACS registers into production PCI discovery and catalog construction.
Using Linux's observed root range, it discovers all **20 functions**, including
the three bridges and their children. Missing functions are modeled as absent;
uncaptured registers cannot silently return invented values. This validates the
scanner on the snapshot, not AML root evaluation or live hardware ownership.

The three root ports advertise ACS `0x1f`, with control `0x1d`: Translation
Blocking is not enabled. Tunix requires all five controls and conservatively
joins root functions, producing **one group**. Linux reports **14 groups**.
This difference is a policy result, not proof that either group list can simply
replace the other. Linux enables Translation Blocking conditionally:
[pci_std_enable_acs](https://github.com/torvalds/linux/blob/v7.0/drivers/pci/pci.c).

All captured functions are currently diagnostic-only under tunix's conservative
capability classifier. Graphics advertises ATS/PASID/PRI/SR-IOV, and NVMe advertises
ARI. These create additional unsupported-extension obligations; takeover currently
refuses the whole segment on their presence. Ordinary ancillary capabilities such
as AER, LTR and L1 substates also need deliberate classification before physical
provider admission. Do not remove these gates globally to make the board pass.

### 5. Physical handoff is still a distinct protocol

`iommu/platform.cpp` refuses physical activation before accessing QEMU fw_cfg.
The Q35 provider's controller identities, quiescence evidence and launch assertion
must remain specific to its virtual fixture. A physical provider needs whole-unit
ownership, device-specific idle/drain evidence, pending interrupt handling and
firmware/SMM obligations before replacing translation or interrupt tables.

The graphics RMRR cannot be discarded or replaced with an unrestricted RAM
identity mapping. Preserving GOP display while managing that reserved domain is
part of the handoff design. The default engine owns the IOAPIC and HPET interrupt
sources: DMAR supplies requester IDs `00:1e.7` and `00:1e.6`, respectively; neither
appears as an ordinary enumerated PCI function. Use the firmware scopes, not a
requirement that those BDFs appear in inventory. IOAPIC ID 2 and 120 pins already
fit the core's bounds.

DMAR flags are `0x01`: interrupt remapping is advertised, but no DMA-control
platform-opt-in assurance is supplied. ExitBootServices alone is not whole-platform
DMA containment evidence. Running Linux's active engines also do not establish
their state on a later cold GRUB boot.

### 6. UEFI and AML require targeted physical qualification

The GOP format fits tunix's existing RGB path and 64-MiB framebuffer bound; its
base is far above RAM. The boot-memory regression now also covers this 256-GiB placement and verifies
framebuffer exclusion, alongside the existing above-4-GiB case. Preserve 64-bit arithmetic,
EFI cache/protection policy, ACPI NVS and FACS, and framebuffer exclusion from
allocator/WB aliases. No i915 modesetting is required for the initial console.

The 530-KiB DSDT fits uACPI's current 1-MiB per-map limit. The early parser's
256-KiB table limit applies to root-directory children, not the DSDT reached by
uACPI through FADT; do not diagnose a DSDT-size boot failure from that limit alone.
All captured checksummed tables passed checksum validation. Individual iASL
disassembly is available; the combined external-table disassembly encountered
duplicate-name errors and standalone DSDT reports unresolved external methods.
These are not evidence that tunix successfully executed this namespace.

The PCI root `_CRS` reads PCI configuration and firmware variables, so the existing
operation-region-denying discovery profile cannot be assumed to enumerate it.
Qualify real SystemMemory/SystemIO/PCI_Config access, `_STA`, `_INI`, `_REG`,
dynamic CPU-table loading, FACS/global lock, SCI/GPE and PNP0C02 reservations.
Some AML contains SystemCMOS and conditional MMIO regions larger than 1 MiB;
their use on this board is not established. Resolve exercised dependencies with
specific adapters and budgets, preserving existing ownership exclusions.

SCI's explicit active-high MADT override is already honored by `acpi_events.cpp`.
FADT marks ASPM unsupported; Linux preserves firmware ASPM settings. Tunix's
query-only `_OSC` policy should likewise retain firmware control until specific
native PCI services exist. `_PIC` selects the IOAPIC routing branch; PIC link
defaults such as IRQ0/IRQ1 are not the routing values to copy into APIC mode.
Linux's thermal-trip and i915 VBT warnings are retained in the raw log; neither
justifies importing graphics or thermal driver behavior into this platform stage.

## Preparation outcome

Boot foundations, physical ACPI, reviewed VT-d formats and the bounded board
provider were implemented and qualified in the later runs below. Current ownership
and source boundaries are in [platform drivers](platform-drivers.md); the
[handoff checkpoint](n100-handoff-work.md) records the initial activation evidence
and remaining general-assignment limits.

## First physical boot and handoff boundary

This section records the initial pre-provider diagnostic contract. Later native
activation, USB and storage qualification supersede its missing-driver status.

The initial image used the embedded root, `AHCI_BOOT=0`,
`PCI_BOOT_ALLOCATE=0`, `PCI_RESOURCES=0`, normal full ACPI, and `LOG_LEVEL=3`.
Keep `IOMMU_BOOT=1`: it reports the missing physical provider rather than
silently suggesting protection. Disable stress/self-tests for the first boot.
This is a **diagnostic boot, without tunix-established DMA protection**. It does
not start hardware services on this board or authorize disk access. No assumptions
about controller state should be imported from the Linux capture.

The early log now records firmware type and framebuffer address/geometry. ACPI
logs each initialization phase at debug level and reports the failing phase,
uACPI status, adapter-failure latch and root count at error level.
Root resource evaluations include the namespace path. The platform summary reports
DMAR revision, decoder admission, unit count and reserved-DMA-region count.
These additions do not read IOMMU registers or change device configuration.

Collect, in order: GRUB/Multiboot memory and framebuffer success; four online CPUs;
ACPI-PM reference and qualified common TSC; full namespace initialization and
IOAPIC interrupt model; complete PC00 root and device inventory; reservations,
SCI/GPE startup; and the explicit physical-handoff refusal. Preserve serial output
if the board's UART is accessible, otherwise photograph the framebuffer checkpoint.
The 800×600 GRUB request can differ from Linux's original 1920×1080 mode; compare
actual base, pitch, bounds and pixel layout rather than requiring identical dimensions.
At this initial survey, USB input and native storage/NIC drivers were still separate
work; the later qualification sections and [Realtek driver](rtl8169.md) record
the implemented paths.

A physical provider must establish the following before engine programming:

1. **Cold-boot state and firmware ownership.** Snapshot engine status and relevant
   device controls through validated reserved apertures. An already active engine
   cannot be replaced using the current backend. Preserve its tables and memory
   until a reviewed transition can establish ownership. ExitBootServices and BME=0
   alone do not prove that firmware/SMM or a device has stopped using memory.
2. **Reserved DMA and display.** Resolve each RMRR's segment, scopes and exact
   inclusive range against firmware memory ownership. Keep those pages out of
   ordinary allocation and service arenas. A future identity-mapped firmware domain
   must cover only validated reserved extents and proven requester aliases, with
   explicit permissions and lifetime. It is not an identity map of RAM. Keeping
   the graphics engine untouched also requires proving isolation from every engine
   being taken over; present group closure does not establish that separation.
3. **Complete requester closure.** Include bridge aliases and firmware-scoped
   IOAPIC/HPET sources even when they have no ordinary PCI function. ATS, PRI,
   PASID, ARI and SR-IOV presence needs checked state/transition procedures. Do not
   classify them as harmless from Linux's later disabled state. Unknown requesters
   and incomplete roots block takeover.
4. **Device-specific quiescence.** Each controller must have a reviewed procedure
   covering firmware ownership, interrupt masking/draining, outstanding DMA and
   readback, followed by BME containment and a retained acquisition token. This
   board's functions initially lacked those providers. The later board handoff
   supplies reviewed quiescence/containment for every requester, with functional
   xHCI, graphics, NVMe and Realtek paths described in the subsequent reports.
5. **Transactional activation.** Reserve all extents/backing before mutation;
   establish all-unit/group closure before modifying the first engine; coordinate
   SCI/IOAPIC transition through the existing protocol. Failure after mutation
   retains state and backing and stops. No partially protected fallback or reuse
   is permitted. Only then may reviewed per-device grants be enabled.

These were the initial physical evidence/provider requirements, completed by the
subsequent qualified board handoff. The captured Linux state and QEMU results cannot
complete them. Initial physical qualification can proceed independently of
implementing a usable USB, storage or network stack.

## Validation of the preparation changes

Evidence remains under `build/n100-hardware/`. ACPI/memory sanitizer tests and
replay of the unchanged physical table payloads pass. The earlier foundation
runs passed required WAITPKG, AUTO and PCID/WAITPKG-masked BIOS service execution,
plus required-WAITPKG OVMF service launch.

The IOMMU runner accepts `--intel-aw-bits 39|48`; Make exposes
`IOMMU_TEST_INTEL_AW_BITS` (default 39). It requires the kernel's selected-walk
marker for every engine as well as normal DMA/IRQ/lifecycle evidence. A 48-bit
QEMU engine advertises both supported walks, so this tests actual four-level
translation, not an emulation of the N100's exact CAP value. The native
48-bit-only capability remains a physical qualification item.


Completed validation:

| Coverage | Result |
| --- | --- |
| Captured ACPI payloads | Four enabled CPUs, one IOAPIC, ECAM and understood DMAR; no payload edits |
| Captured PCI/DMAR replay | 20 functions; reserved-DMA and conservative group gates retained |
| VT-d 39-bit, one/two engines | BIOS and OVMF DMA/IRQ, isolation, retirement and regrant passed |
| VT-d 48-bit, one/two engines | BIOS and OVMF DMA/IRQ, isolation, retirement and regrant passed |
| VT-d 48-bit queue pressure | Sequential BIOS/OVMF two-engine queue completion and retry passed |
| VT-d 48-bit fault overflow | Sequential BIOS/OVMF containment of the affected unit with peer progress passed |
| AMD-Vi regression | BIOS/OVMF one/two-engine DMA/IRQ and lifecycle passed |
| ACPI hardware regression | BIOS/OVMF Q35/i440FX live-region, denied-access and `_OSC` profiles passed |
| Host policy/parser tests | ACPI, boot memory, PCI, IOMMU scope/takeover and ACPI resources passed under sanitizers |
| Service execution | Final required-WAITPKG (pinned), AUTO, masked PCID/WAITPKG fallback, and required-WAITPKG OVMF passed |
| Diagnostic image | BIOS/OVMF with HPET disabled, 5 GiB RAM and two vCPUs reached keytest through live ACPI and the PM reference |

All VM evidence is functional qualification, not native device or performance
qualification. Final queue/overflow and service runs were sequential, with two
vCPUs. The two queue targets were initially invoked together; those preliminary
runs are not used as the sequential qualification evidence.

Reproduce the diagnostic images without installing or changing a host boot entry:

```sh
make -j2 BUILD_DIR=build/physical-preflight disk disk-uefi \
  BUSYBOX=0 BASH=0 SELF_TESTS=0 SCHED_DEBUG=0 PERF_TESTS=0 LOG_LEVEL=3 \
  AHCI_BOOT=0 PCI_RESOURCES=0 PCI_BOOT_ALLOCATE=0 IOMMU_BOOT=1
```

The EFI artifact is `build/physical-preflight/images/tunix-uefi.img`; it contains
GRUB and the kernel at the removable-media path. The BIOS artifact is separate.
This profile starts keytest rather than an interactive shell; physical keyboard
input is not expected yet. It runs normal ACPI initialization methods and is not
a promise of a read-only firmware boot. Neither image was deployed to a physical
disk or booted on the board. `build/n100-hardware/implementation-manifest.json`
records final source/image hashes and the retained validation artifacts.

## Native clock/wait and handoff survey (2026-10-30)

The diagnostic payload `134cd8ddeceda84e2ce465ad979428b6b99f52cfba40fac3e15c58aefff0f8c5`
booted through the existing one-time GRUB entry. Transcribed screenshot evidence
is in `build/linkr/recording-tgtfmwbq/screenshots.txt`; frame identifiers
`frame-000105.jpg` and `frame-000161.jpg` identify common-clock admission and the
completed ring-3 workload. Original images were removed after transcription.

All four local TSCs were admitted. The unchanged common-clock checks passed at
806400000 Hz; the worst remote round trip was 11678 ticks against the 40320-tick
(50-us) limit. Libc's fault-contained CPL3 probe reported advertised/usable masks
both equal to 2 (WAITPKG), and all 32 bounded UMONITOR/UMWAIT calls completed with
403-tick budgets. This establishes native execution, not wait residency or
monitored-store latency. The previous native common-clock fallback has not been
reproduced with rejection diagnostics; do not infer its cause from a different
machine. A local AMD KVM diagnostic boot did reject a 294722-tick round trip
against its 214546-tick limit, with the remote timestamp inside the bracket.
No clock bounds or retry policy were changed.

The copied firmware confirms two DRHDs and the graphics RMRR spanning
0x7c000000 through 0x807fffff inclusive. The production scope resolver reports
`reserved-memory` for every function because its current policy rejects RMRR
obligations globally. This is distinct from the earlier physical-platform gate,
which also remains closed.

PCI command snapshots include enabled bus masters;
firmware handoff cannot be modeled as an already-quiescent collection of devices.
No IOMMU register access, device reset, configuration write or identity mapping
was added by this survey. Next physical activation work must address reserved
memory, firmware/display ownership and per-device drain/interrupt quiescence;
it cannot safely consist of bypassing the KVM/provider check.

After the successful workload and first overview, Linkr began returning HTTP
responses containing `{"code":1,"message":"snapshot failed"}` instead of JPEGs.
The recorder retains these failures; the completion and clock evidence above
predates them. A capture failure does not establish whether Tunix stopped or
whether the remote video path failed. Re-establish screen capture before the
next physical test.

Local validation for this survey passed diagnostic UEFI boots both without an
IOMMU and with emulated VT-d (including resolved scope output), the 169-object
GPR audit, sanitizer scope tests, and sequential required-MWAITX/AUTO/masked
service-execution runs. Required and AUTO modes recorded hardware helper calls
without PAUSE fallback; masked mode recorded zero hardware calls. These remain
AMD-host emulator results, independent of the native WAITPKG evidence.

After the user restarted the system, Linkr capture recovered. A second boot of
that same payload again passed common-TSC admission at 806400000 Hz and completed
32/32 CPL3 WAITPKG calls (`build/linkr/recording-6rtk5xtg/frame-000070.jpg`).
The repeat recorder requests two frames/second instead of five. The replay reached
page 15/16 with snapshot start=0, dropped=0 and limited=0; capture remained usable
past the previous failure point.

This does not identify the cause of the earlier
Linkr failure or establish long-term clock/wait qualification.
The 150-second recording finished with 285 successful captures and six failed
requests. A subsequent live screenshot showed replay cycle 3, page 1/16, still
with no transcript drops or truncation. The N100 remains running this diagnostic
payload; the Linux default boot selection is unchanged.

## Evidence retention

At the user's request, all 640 Linkr screenshot/response files were transcribed
and then deleted. Each recording's `screenshots.txt` retains frame-labelled OCR;
`build/linkr/ocr-index.jsonl` retains hashes, extraction type and confidence.
OCR is approximate, particularly hexadecimal addresses and zeroes. Consult
`build/linkr/verified-results.txt` for manually checked key values, including
6943 ticks versus the 40320-tick common-TSC limit in the repeat boot.
Duplicate transfer payloads, the redundant AML archive, temporary OCR data and
obsolete staging files were also removed. Extracted AML and relevant regression
logs remain. Historical `.jpg` references now identify transcript sections,
not files that still exist. Future captures should follow the same extract,
verify and delete policy instead of accumulating image archives.

## WAITPKG timing and VT-d register survey

The diagnostic workload now checks expired deadlines, 1024/4096-tick deadlines,
the unchanged 4096-tick OS cap with a longer requested deadline, prechanged words,
and bounded cross-core store handshakes. It reports sample counts, migration
filtering and inconclusive results. The final store qualification requires a
post-store MFENCE/timestamp before the wait-return timestamp. This measures
functional timing/wakeup behavior, not C-state residency or power consumption.
The probe uses the existing libc execution gate; unavailable hardware skips it.
The control/CF semantics follow Intel's
[UMWAIT instruction description](https://cdrdv2-public.intel.com/789573/252046-sdm-change-document.pdf).

The first timing payload, SHA-256
`c4b2a9912bc96e268633a82590185635ec6b10f2915bad6c6b3847ebc5a7adca`,
produced these native medians in `build/linkr/recording-gn8wz40c/screenshots.txt`:
expired 94 ticks, 1024-tick deadline 1057, 4096-tick deadline 4144, and a
65536-tick request capped at 4165 (CF set in all 128 samples). Prechanged words
returned in 20 ticks. There were 127 different-core, stable-CPU store observations,
all earlier than the timer baseline, median 1197 ticks. Those initial store
observations used a pre-store timestamp; the tightened post-store test must be
validated separately before using it as the final store-completion evidence.

The read-only VT-d survey uses a reader with no write operation and UC mappings
whose PTEs are checked read-only. Optional queue/interrupt registers are read
only when advertised. Status and table pointers are sampled again and must be
stable; no tables, fault records or queue entries are followed. The register
layout follows the [Intel VT-d specification](https://cdrdv2-public.intel.com/831418/vt-directed-io-spec.pdf).
Observed on the same physical boot:

| Unit | Version | CAP | ECAP | GSTS / RTADDR / FSTS / IQA / IRTA |
| --- | --- | --- | --- | --- |
| Graphics, `0xfed90000` | `0x40` | `0x01c0000c40660462` | `0x029a00f0505e` | All zero |
| Default, `0xfed91000` | `0x50` | `0x00d2008c40660462` | `0x00f050da` | All zero |

Both engines were inactive on this boot. This observation does not prove devices
are idle or that a future boot will have the same state.

`inspect_intel_route` now exposes observed engine/requester routing and exact
half-open RMRR extents, including reservations inherited through conventional
requester aliases. It publishes no valid result on missing scope paths, unknown
scope kinds, invalid extents or output overflow. It is an observation API only:
`resolve` and the default `TakeoverPlan::prepare` retain the global RMRR refusal.

The explicit physical-policy entry point requires a trusted live review of every
function and reservation; it is not selected by these observations. Physical activation
still needs reserved-memory ownership, group closure, graphics preservation and
controller-specific drain/interrupt quiescence. The native catalog currently has
one conservative isolation group, so graphics/default-engine independence must
not be assumed merely from distinct DRHD addresses.

### Final post-store qualification

Payload `3aafbe1fd461b5a280e716c62505ff70f7494048c07cf063765b5cb0e872d218`
passed the tightened test on the N100. In
`build/linkr/recording-_xj6_jdx/screenshots.txt`, frame `frame-000079.jpg`
records 128 samples per timer case: expired median 94 ticks, 1024 deadline 1057,
4096 deadline 4144, capped 65536 request 4165 (128 OS-cap indications), and
prechanged median 19. All 127 eligible cross-core store samples confirmed the
post-store fence timestamp before wait return; all returned before the timer
baseline, median 1186 ticks. The reported timing and store-wake results both
passed. This completes the bounded native WAITPKG functional qualification for
this profile; it is not a power/residency benchmark or exhaustive stress result.

The same boot's observational routing identified graphics requester 0x10 on
0xfed90000 with exactly [0x7c000000,0x80800000). Other inspected requesters
route to 0xfed91000 without an RMRR obligation. Original activation still refuses
reserved firmware: these observations do not establish safe unit/group takeover.

Host sanitizer tests cover read failures, changing register controls, missing
hardware, optional-register absence, RMRR scope errors, range overflow and
requester aliases. Existing takeover/refusal tests pass. KVM UEFI boots validate
read-only register PTEs and routing output; required MWAITX, AUTO and masked
fallback service tests pass sequentially. The final kernel GPR audit covers 170
production objects. Native results above are separate from emulator coverage.


## Firmware graphics layout survey (2026-10-30)

Native payload `58c07651114e5064a5c990e73f46d696544861433109e7cf1fb500e0c96043ab`
completed userspace and retained the display. The GPU and host-bridge configuration
samples were stable across repeated reads. Manually verified captures are
transcribed under `build/linkr/recording-c2wkxvw4`; screenshots were deleted.

| Evidence | Value |
| --- | --- |
| Host and GPU GGC | `0x2c1` |
| Host/GPU BDSM | `0x7c800001` (GPU high DWORD zero) |
| Host BGSM | `0x7c000001` |
| Host TSEGMB / TOLUD | `0x7b000001` / `0x80800001` |
| GPU command | `0x7` |
| Assigned BAR0 / BAR2, including flags | `0x6000000004` / `0x400000000c` |
| Data stolen extent | `[0x7c800000,0x80800000)` (64 MiB) |
| Firmware RMRR | `[0x7c000000,0x80800000)` (72 MiB) |

Both DSM and the full RMRR pass the production predicate requiring reserved
coverage in both boot memory maps. The register layout accounts for an 8-MiB GTT
reservation followed by 64 MiB of data backing. This is necessary layout evidence,
not proof of live translations, firmware release, isolation or DMA ownership.
The approved temporary design retains this graphics state under kernel ownership;
the eventual replacement is a native driver with Tunix userspace service isolation.
No physical IOMMU activation or graphics configuration writes occurred.


The follow-up native payload
`188a8d1252f178f9d652ca1375aeaf4a019c05e018d7a21f02936283098de825`
completed the read-only 8-MiB GGTT scan and reached userspace with the display
intact. All 16,384 present entries were within the reserved extent; no unsupported
entries or absent framebuffer mappings were reported. The scan double-reads each
entry and has a 10-second bound; it does not claim an atomic snapshot or prevent
later firmware changes. Evidence is transcribed in
`build/linkr/recording-1iz1tpgj`, with manually verified results in JSON.
The later controller-survey payload also passed the tightened reserved-bit checks.

This boot independently rejected common TSC at CPU 2, round 7: the round trip was
52,946 ticks against the unchanged 40,320-tick limit. Before/remote/after were
14,493,345,778 / 14,493,398,551 / 14,493,398,724. Clock selection fell back to
ACPI-PM and WAITPKG correctly skipped. The rejection precedes the GGTT survey;
it is not evidence of a graphics-probe effect. Earlier passing bounded WAITPKG
runs remain functional evidence, not a claim that every boot qualifies.

Remaining handoff work: retained whole-group ownership and firmware obligations,
controller-specific drain/IRQ quiescence, and an activation path that installs
the restricted graphics domain before translation. The engine can now prepare a restricted reserved-memory context before translation,
but the physical-platform refusal remains until the board provider is qualified.


## Native controller state (2026-10-30)

Payload `4a14a437fcb318eb1455a0f3983f95a47c1d3aa40d12c5140e52346c9731adfc`
reached userspace with the display intact. Captures are transcribed under
`build/linkr/recording-_31egn5x`; manually checked values are retained in
`verified-results.json`, and all 97 distinct screenshot files were deleted.
No controller or remapper writes were made by the survey.

- GPU ATS, PASID, PRI and SR-IOV controls were all zero. NVMe ARI control was zero.
  These are live disabled-state observations, not permission to ignore capability
  checks on later boots.
- Both xHCI controllers: version/length `0x1200080`, USBCMD `0x8`, USBSTS `0x1`,
  legacy capability at `0x846c`, support `0x2201`, control zero. Both were halted;
  neither BIOS-owned nor OS-owned semaphore was set. The provider must still claim
  OS ownership, mask interrupt sources and verify the halted state again.
- I2C `54e8`/`54e9` and GSPI `54ab`: command `0x4`, PMCSR `0xb` (D3hot).
  UART `54a8`: command zero, PMCSR `0xb`. MMIO reads were deliberately skipped:
  memory decoding is disabled and these functions must not be awakened merely to
  inspect their DMA engines.
- NVMe: command `0x6`, PMCSR `0x8`, CAP `0x30:0x3c0303ff`, version `0x10400`,
  CC `0x460001`, CSTS `0x1`. The controller remains enabled/ready and needs normal
  shutdown before disabling it; a BME-only transition is insufficient.

The refreshed Linux report in `build/linkr/linux-pci-handoff.txt` supplies BAR-size
and identity references only. Linux driver state is not firmware handoff evidence.

Capture retention update: after recording the verified values in this report,
obsolete screenshots, OCR transcripts and per-frame indexes were deleted at the
user's request. Recording directory names above are historical evidence IDs;
compact verified-result JSON remains where available.


## First explicit physical handoff attempt (2026-10-30)

Opt-in payload `c1c352d072973b1561ee09c2e483acc8417c16af3a44a4676a26c731c2e35d35`
passed its read-only graphics survey and paused SCI/AML, then refused a resource
claim for requester `0xa8` (I2C `00:15.0`). Frame 167 of recording `t4vemlhs` was
manually verified. The kernel halted in phase 19 with backing retained and display
intact. Controller stop callbacks and VT-d initialization had not run: no DMA or
interrupt remapping activation is claimed.

The provider had required a nonzero assigned BAR even for firmware-disabled LPSS.
Linux's later assigned BAR is not evidence of its boot-time value. The next payload
allows a zero-base BAR only for a reviewed LPSS function still in D3hot with both
decoding enables clear; it neither assigns the BAR nor wakes/enables the function.
It also prints all six raw BARs on claim refusal, so another mismatch is observable.
Host tests reject this exception for awake/decoding-enabled devices, nonzero bases,
other device kinds and inaccessible PMCSR. The actual cause of this first refusal
remains unconfirmed until native BAR evidence is captured.


The next native payload `3828f0abace430e6cda9c68458b0f8903a47e8b1bb408863fdf8e39fdfb7bf77`
confirmed unassigned BARs on all four sleeping LPSS functions: RIDs a8/a9/f0/f3.
The new rule retained D3hot and disabled decoding, and all resource claims passed.
Both xHCI controllers, NVMe, the other contained functions and three bridges passed
their stop/containment callbacks. Graphics qualification again reported 16,384
present entries with no outside/unsupported/missing mappings. The boot then halted
in phase 19 after the final bridge, before the whole-platform-ready marker and
before VT-d initialization. This isolates the remaining failure to HPET/platform
source containment or final whole-unit verification; the current evidence does
not distinguish them. Display remained intact.

Frames 170/177 of recording `9cw4vfb3` were manually verified, summarized in JSON,
and screenshots/transcripts deleted. The next payload adds HPET register and
failing-function readbacks. Its host configuration-function BME check preserves
the entire discovered command word (including firmware SERR policy), rather than
assuming exactly 0x6; low decode/master bits must still be 6. Host tests reject
configuration drift, wrong decode bits and a wrong class. The cause of the final
gate failure remains unconfirmed pending these native readbacks.

## HPET containment blocker isolated (2026-10-30)

Payload `5368dd7c4364a48c40f357818074aca754107c8e1c448efebb3ccf8b8fac8a55`
was checksum-verified after installation in the existing ext2 GRUB payload slot.
Linkr recording `npbwnd9x` confirmed all endpoint/bridge containment callbacks
again completed. HPET at `0xfed00000` (memory space) reported capability
`0x31aba858086a701`, eight timers. Timer 4 configuration remained `0xcc000`
before/after clearing bits 2 and 14. The provider refused platform-source
containment and stopped at phase 19, before whole-unit verification or engine
initialization. The framebuffer remained visible. Native VT-d is still not
qualified or enabled by this run.

The failure was a software readback condition: bit 14 is the processor-message
routing selector, which Intel message-only timers can hardwire to one. Bit 2
is the standard interrupt gate and was already clear in the observed value.
The replacement HPET driver helper disables/verifies bit 2 across all timers
without changing the main counter or routes. See `platform-drivers.md` for
specification references and failure tests. This correction needs another native
boot; no host-command or later engine result can be inferred from this capture.

## First successful native VT-d activation (2026-10-30)

Payload `5785432889c3546dd141ab36ec4d8e9d1da3182b4a63557995f8b931c0765c8f`
was installed with checksum verification and booted once through the existing
ext2 GRUB entry. Linkr recording `zajdx9wx`, manually checked frames 152, 176
and 206, establishes:

- HPET interrupt containment passed; complete platform verification passed.
  Host command was `0x6`, matching discovery, class/revision `0x06000000`.
- Default unit `0xfed91000`: GSTS `0xc4000000`, RTADDR `0x21a2000`,
  no preserved requester. Graphics unit `0xfed90000`: GSTS `0xc4000000`,
  RTADDR `0x21a5000`, preserved requester `0x10`. Both reported 48-bit,
  four-level second-stage tables and verified queued completions.
- Both interrupt-remapping enables completed with GSTS `0xc7000000`.
  In engine order (default, graphics), IRTA readbacks were `0xf6a00a` and
  `0x21d8007`. Compatibility-format blocking was requested with CFIS=0.
- Normal runtime reported two ready units, default-deny DMA, remapped IRQs,
  zero device grants and zero userspace device bindings. The platform summary
  and later live overview both reported DMA and interrupt remapping active.
- Four CPUs, CET and PCID active; common TSC qualified at 806400000 Hz.
  Userspace init reached the embedded root/console and timer-sleep checks.
  WAITPKG timing and store-wake both passed: 127 cross-core samples, 127 early
  completions, worker joined. The initial 32-instruction execution probe alone
  is not the timing proof; the subsequent full test supplies it.
- Firmware scanout remained visible at 800x600x32, physical aperture
  `0x4000000000`, through userspace and continuing diagnostic replay.

This is a successful controlled native activation, not general physical device
assignment qualification. The exact reviewed board retains all devices and
backing; only the checked graphics reservation has a present DMA context.
No deliberate forbidden DMA/IRQ injection, device restart/regrant, native storage
or USB use, exhaustive SMM coverage, or long-duration reliability was tested.
Diagnostic advisory text about physical qualification refers to that broader
remaining work; actual activation is established by the above register readbacks.

The 120-second recording saved 147 distinct frames; all were transcribed before
cleanup. A later manual check showed replay cycle 2 continuing with no visible
fault/panic. Screenshots and OCR scratch were deleted after retaining this
summary and compact verified JSON. This observation is not a long-duration test.

### Native USB transport qualification (2026-10-30)

The explicit xHCI diagnostic now enrolls both controllers behind VT-d, with
34 scratchpads each, and completes command DMA plus remapped MSI. The PCH
controller enumerates Linkr 1d6b:0104 on USB 2 port 3 (91-byte configuration),
receives a real eight-byte keyboard report from Linkr keyboard injection, and
retires a subsequently submitted interrupt transfer through Disable Slot.
The internal 8087:0026 Bluetooth device enumerates on port 10 (200-byte
configuration); this does not enable a Bluetooth driver. Both VT-d units remain
active and boot reaches the replay loop.

Two native-only issues were found: interface-recipient HID descriptors must be
requested after SET_CONFIGURATION, and a doorbell already in flight can race
slot disable. The latter produced Endpoint Not Enabled, code 12, with slot 1,
endpoint 3 and pointer zero. That notification is accepted only for a known
closing endpoint; it is never treated as transfer completion. Disable Slot
completion remains mandatory before storage reuse. Unknown events still stop.

The successful diagnostic payload SHA-256 is
`148d0c5c42d1b8e17d30d2c27b4afc51bd67e0d7e89b59d97f7a8f0faffbb572`.
This qualifies the diagnostic transport/retirement path, not yet the persistent
native input service, shell, hotplug or keyboard LEDs.

### Persistent native USB input (2026-10-30)

The first persistent payload reached BusyBox with both VT-d units active and all
three Linkr HID interfaces published, but its input service rejected the keyboard
descriptor. Linux sysfs supplied the exact 60-byte descriptor now retained in
`tests/hid_keyboard_test.cpp`: logical selectors extend to 255 while declared
keyboard usages end at 145. The parser now accepts declared keys and rejects
undeclared selectors per report. Its LED report also includes Generic Indicator
(LED usage 0x4b); that bit is explicitly kept off alongside lock LED writes.

Corrected payload SHA-256
`dfd42e8a086daba7a4b7989b147a9bf792a68998e3ca7d911e51e65419856343`
booted once through the existing ext2 GRUB slot, with installed checksum verified.
Linkr recording `i2uxpb14` establishes signed input/terminal startup, keyboard
interface 32 acceptance, completed interrupt-OUT LED output, and real USB input
without a PS/2 controller. BusyBox executed `echo native-usb-ok` and
`ls /bin | grep busybox`. Backspace editing produced `abc` through canonical
`cat`; Ctrl-Z stopped it, `fg` resumed it, Caps Lock produced `ABC`, and Ctrl-C
returned to the shell. An 800-ms held key produced repeated characters and stopped
on release. These are functional observations, not timing or throughput claims.

The first injected command lost one character while temporary first-report probes
printed to the framebuffer. Subsequent commands passed; the probes have been
removed from the ordinary input path. This run does not establish high-rate input
reliability. LED transfer completion is established, not observation of a physical
lamp on the Linkr gadget. Physical unplug/reconnect remains pending.

## Native reboot and shutdown (2026-10-30)

Commit `d5190fe` was built with `make -j2 usb-hardware-uefi`; the installed
standalone EFI SHA-256 was
`1ba5f5510e231a5f20812984aebbd2acb783d3a5a8c7ce0144cd3b886388a908`.
The existing one-time GRUB entry loaded this embedded-root USB-shell payload,
with exact-board handoff, VT-d protection and the signed input/terminal services.
No source fixes were needed for either power command.

Linkr recording `sksuhha0` captured the typed `reboot` command, subsequent
firmware splash (frame 260), and Linux recovery without manual reset. Linux
reported an empty GRUB `next_entry`. A read-only FADT dump at offset 116 was
`01 08 00 01 f9 0c 00 00 00 00 00 00 06`: SystemIO, byte width, zero bit offset,
byte access, address `0xcf9`, reset value `0x06`. This selects the narrowly
authorized FADT reset path described in [power control](power.md).

The same payload was booted once more. Recording `2544mznn` captured `shutdown`
at the Tunix prompt, followed by loss of HDMI capture. The user independently
confirmed physical power-off and powered the machine back on. Linkr then
verified Linux recovery and an empty one-time boot selection. Video loss alone
was not treated as proof of S5; the physical confirmation completes this check.
The default Linux boot entry was unchanged.

Captures were transcribed, representative frames visually verified, and JPEGs
and redundant OCR/index data deleted. Concise verification and image/frame hashes
remain under `build/linkr/power-validation` and `power-shutdown-validation`.
These are native reset/S5 checks with an embedded root, not native storage flush
qualification, general suspend/resume support or service-stop orchestration.

## NVMe read-only qualification (2026-11-03)

Linux confirmed the existing Phison `1987:5015` at `02:00.0`, BAR0
`0xa0300000`/16 KiB, nine MSI-X vectors, table at BAR0+`0x2000` and PBA at
BAR0+`0x3000`. The 476.9-GiB namespace contains Linux ext4, a 1-GiB FAT32 ESP
and the 29.5-GiB ext2 partition labeled TUNIX. No partition provisioning or native
NVMe writes are part of this qualification.

The new driver consumes the board's retained whole-platform handoff and exposes
read-only block geometry. Two initial boots activated both VT-d units and
reached NVMe RDY, but Identify timed out with CQ status zero and no DMA fault.
Both stopped with protection/backing retained. The second diagnostic established
`opcode=6 head=0 tail=1 CQ-status=0 CSTS=1 fault=0` (Linkr recording `yblsjz9z`,
visually checked frame 137). Screenshots are deleted after transcription.

The handoff had also disabled BME on the upstream root port. That bit gates
upstream memory requests, even when the endpoint's own BME is enabled; see
[Intel's root-port command register description](https://cdrdv2-public.intel.com/631120/631120-002.pdf).
The provider now admits a checked single-child NVMe path and reopens its root
port only after the exact requester domain is prepared, DMA mappings completed,
and interrupt remapping is active. The whole-platform lease remains retained;
no other endpoint is enabled. Host tests reject shared downstream paths,
changed bus ranges and invalid parent topology.

The corrected payload SHA-256
`73568329ae52c3853ff12591a193bde510efe20d3bcd7bff5f4821726b3eed7e`
passed native read-only qualification. Recording `kt5a08s7` (visually checked
frames 125/140/161/292) shows root-port RID `0xe6` command `0x407`, protected
requester `0x200`, NSID 1 with 1,000,215,216 sectors of 512 bytes, four I/O queues
and sixteen actual remapped completion interrupts during the probe. GPT discovery
found three partitions; the FAT32 ESP root contained `EFI`. Both VT-d units
remained active, and USB input reached BusyBox; `lsblk` reported a read-only
NVMe disk at `0000:02:00.0`.

The Linux ext4 partition and existing TUNIX ext2 partition were refused by the
filesystem parser. A subsequent read-only Linux `dumpe2fs -h` query confirmed
TUNIX is clean, uses 4096-byte blocks and advertises `ext_attr resize_inode
dir_index filetype sparse_super large_file`. That first driver revision rejected
`resize_inode` and `dir_index`; this was a filesystem admission limit, not evidence
of failed NVMe reads. The follow-up below removes that admission limit. No format changes or native Write commands were issued.

The typed Tunix `reboot` command completed normal NVMe shutdown, retained backing
and reset through ACPI (frame 502). Linux returned without manual reset (frame
620); GRUB `next_entry` was empty and the default Linux entry unchanged.
This qualifies controller SHN/SHST shutdown following read-only use, not native
write durability, filesystem flush, surprise removal or power-loss recovery.
Concise verified evidence remains in `build/linkr/nvme-verified.txt`; captures and
obsolete transfer staging are removed after transcription.

### ext2 feature admission follow-up (2026-11-03)

The FreeBSD-derived HTree implementation and checked `resize_inode` preservation
passed a second read-only native probe. Payload SHA-256
`4e16c1dbea7e8c7b19f35126323c068b6462d2e2ba6eb32587bff3351d3e299b`
used the existing one-time GRUB entry without changing the default Linux boot.
Recording `3q105e81`, visually checked frame 155, shows:

- Namespace 1, three GPT partitions, read-only block geometry; both VT-d units
  and remapped interrupts remain active.
- Partition 1 (Linux ext4) remains unsupported and untouched.
- Partition 2 FAT32 root contains `EFI`.
- Partition 3 ext2 root is accepted and enumerates `.`, `..`, `lost+found`, `tunix`.
- Completion reports one disk, one FAT32 volume, one ext2 volume and 1,285 NVMe
  interrupts during this probe.

Linux's preceding read-only inode query showed root inode 2 has flags zero and
size 4096. This native result therefore qualifies the existing resize layout and
`dir_index` feature admission, not indexed-directory traversal on hardware.
Host/e2fsprogs interoperability and AHCI/NVMe VM fixtures cover actual HTree
lookup, collision traversal, conversion, splitting and mutations; see
[ext2](ext2.md). This probe did not qualify writes; the following section records
subsequent native write qualification.

This boot selected ACPI-PM after common-TSC round-trip qualification failed on
CPU 1, round 3. It supplies filesystem functionality evidence, not new WAITPKG or
clock-performance qualification. USB input reached the BusyBox shell.
The typed `reboot` command returned to Linux without a manual reset. Linux
reported an empty GRUB `next_entry`; the default entry remains unchanged.
Concise checked evidence is in `build/linkr/ext2-verified.txt`. Captures and
obsolete transfer files were deleted after verification.

## NVMe/ext2 native write persistence (2026-11-03)

The explicitly authorized write profile binds TUNIX partition GUID
`8aac15b6-3e38-4a5a-8878-9314b3482206` and ext2 UUID
`31e1a996-b8ff-421f-abbb-b4da237ad1eb`. Linux preflight found the partition
unmounted and clean; offline e2fsck passed before deployment. No partition was
formatted. Payload SHA-256
`1e963a3e1d59e32b610a113fcc9a971e16eb3afcccb033f3f6b24e8fe9d85494`
uses the existing one-time GRUB entry and embedded USB shell. Its verified `/mnt`
extent is partition 3, LBA 938338304, 61876224 sectors of 512 bytes. The backend
rejects writes outside this extent before staging or hardware publication.

Boot one created `/tunix-write-20261103` on that filesystem, wrote a unique text
marker and copied the 1,854,000-byte BusyBox executable there as `sh`. The copied
shell executed successfully. Tunix `reboot` returned to Linux, where offline
`e2fsck -fn` passed all five phases and the superblock state was clean. The
partition was not mounted or modified in Linux between these two Tunix boots.

Boot two read the exact marker and original executable size, then executed the
disk-backed shell successfully (`N100-REBOOT-READ-PASS`). This proves persistence
across clean Tunix reboots on this controller, beyond emulator-only coverage.

The second session appended another marker and renamed the file to `proof`.
After another Tunix reboot, Linux verified both lines byte-for-byte and the
copied executable against the original SHA-256
`2b730ebab5b415e859d3bee684f5c2776f2f5c4e0225caf76e54819537284156`.
The ext2 state was clean and offline e2fsck again passed all five phases; no
repair was run. GRUB `next_entry` was empty and the default Linux entry unchanged.

These results qualify file creation, data writes, append, rename, disk execution
and clean reboot persistence through this N100 NVMe/ext2 path. They do not
qualify abrupt power loss, native writable S5, surprise removal, general physical
assignment or indexed-directory splits on this disk. The small test directory
remained linear. The first boot used ACPI-PM after common-TSC qualification
rejected a round trip; this is functional evidence, not a timing benchmark.

Host write-window/protocol tests and the full host suite passed. Equivalent
UEFI/KVM two-boot tests passed with VT-d and AMD-Vi, checking external e2fsck and
unchanged bytes outside the partition. The mismatched-GUID fixture refused
without changing any byte. See [the explicit profile](nvme.md) for build controls.
Concise native evidence is in `build/linkr/nvme-write-verified.txt` (recordings
`awul1n9b` and `4tfomgrw`); verified captures and transfer staging are removed.
The copied test executable and temporary metadata backup were removed after
verification. The small two-line `/tunix-write-20261103/proof` remains on TUNIX
(`/mnt/tunix-write-20261103/proof` in this test payload). Linux is running, the
partition is unmounted, and a final post-cleanup offline e2fsck also passed.

## Installed ext2 root (2026-11-04)

The existing TUNIX filesystem now contains the current OS tree and boot payload;
no reformat was needed. The installer verified 74 entries (including every
selected recovery member), hashes, modes, root ownership and symlink targets.
Offline e2fsck passed before and after installation. Existing diagnostic payloads
and the earlier persistence proof were preserved.

`/etc/grub.d/42_tunix_root` supplies **Tunix (ext2 root)**, entry ID `tunix-root`.
It searches for filesystem UUID `31e1a996-b8ff-421f-abbb-b4da237ad1eb` and
chainloads `/tunix/installed/tunix-root.efi`. Linux remains the default; use
`sudo grub-reboot tunix-root` before a Linux reboot for one-time selection.
The older diagnostic entry remains separate. Rebuild and staging commands are
in [NVMe](nvme.md); `/etc/tunix-install.json` records the installed inventory.

Payload SHA-256
`14d90bdf3179203acf33ce788bd63698d6446459b5e85577911ba5e57a999de0`
booted with `verified root partition=3; bounded writes enabled` followed by
`ext2 root active; devfs=/dev embedded=/recovery init=authenticated-embedded`.
The USB shell read the disk marker, listed the installed commands and libraries,
read the earlier persistence proof, and executed `/bin/sh` successfully.
Init remains authenticated embedded code; applications use the writable disk root.

The full host suite, GPR audit and a two-boot UEFI/KVM disk-root fixture passed;
the latter also checked persisted bytes, executable contents, e2fsck and unchanged
bytes outside the selected partition.

A native write to `/tmp/n100-root-proof` survived clean Tunix reboot. Linux
verified its exact bytes through debugfs and offline e2fsck passed all five
phases. A second native boot again reported the ext2 root active. The machine
was left running with the installed USB shell; subsequent ordinary reboots still select Linux.
Concise evidence is in `build/linkr/n100-root-verified.txt`; transcribed captures
and temporary transfer files were deleted. This does not extend the earlier
qualification to power-loss recovery or native writable S5.

## USB disconnect diagnostics and power-button policy (2026-11-04)

The mouse disconnect reproduction showed controller-wide containment after
controller 1, slot 3 (VID 046d, PID c548) published three HID interfaces. The
keyboard then stopped because containment withdraws every interface on that
controller. The original message did not identify the rejected completion;
new diagnostics retain its slot, endpoint, code, pointer, port status and phase.

Payload `a190d7f8cbea1d172372a8599fa881b5fdad609fab4ffc88fd41bd28a092ad0d`
adds init-owned physical power-button reboot policy and automatic bounded disk
logging. Linux exposes `PNP0C0C:00`. The payload reached the USB shell and a live
read confirmed `/var/log/kernel-00.log` contains kernel records. The user reproduced keyboard loss and confirmed that a short physical power
button press cleanly returned the N100 to Linux. Offline e2fsck passed and the
superblock state was 1. The 13,081-byte log transferred successfully with SHA-256
`448e8a79a412b347b6fab7e39564af4a738fcfca79f0547172adef54758c42a9`.

The saved failure was an owned transfer on controller 1, slot 3, endpoint 3:
completion code 4, residual 64, pointer 0x54120, control 0x3038000, root port 2
status 0x202a0, retiring=0. The port was already disconnected when the worker
rejected the completion. This identifies the event-before-retirement race, and
qualifies file-backed logging plus keyboard-independent physical reboot after
USB containment.

Fixed payload
`18fb5a802066cd015cae9adf387405d2f772aa715e6a044a1e237662a58254cb`
passed the same native mouse connect/disconnect test: controller 1, slot 3
retired normally, while the keyboard remained usable. Both the user's `ls` and
a Linkr-injected shell command completed afterward. This qualifies the observed
root-port HID disconnect; it does not qualify arbitrary hub disconnect races or
general recovery from unknown controller completions. Intel and AMD UEFI/KVM
runtime tests also passed mouse removal with the keyboard remaining usable;
the Intel hub fixture and host completion-policy replay passed.

After a clean `/bin/reboot`, Linux recovered the 12,925-byte
`/var/log/kernel-01.log` (SHA-256
`1144059fe477029ed520fbe9e7b14952d871ab689bd7f94113655c4fc492a6e9`).
It records normal slot retirement with no controller containment. Offline e2fsck
passed all five phases and the superblock clean state was 1. The N100 was left
in Linux after verification; the fixed Tunix payload remains installed.

An initial retry stopped safely before init because the preceding forced reset
left ext2's clean flag clear. `e2fsck -fn` returned zero for structural consistency
but did not clear that flag; a normal Linux mount/unmount retained it. Offline
`e2fsck -fp`, followed by read-only verification and an explicit clean-state read,
restored admission without reformatting or bypassing Tunix's checks.

UEFI/KVM root tests passed ordinary reboot, shutdown and ACPI-button-triggered
reboot, including saved log readback, clean-state checks and e2fsck. NVMe two-boot
persistence, unsupported-power BIOS checks, host tests and GPR audit also passed.
See [power](power.md) and [kernel logging](kernel-log.md) for policy and limits.

## Canonical-cache I/O follow-up qualification (2026-11-07)

Payload `78a3d1492297e6bd05f44a53fc97243ca7f15a517959962cc6efe82773e0dd21`
booted once through the installed ext2-root GRUB entry. The checked payload and
its inventory hash were updated; the previous payload was retained until
qualification, then removed. Linux remains the default. No partition was
formatted, and Tunix storage writes remained within the verified TUNIX partition.

The current kernel log, **`/var/log/kernel-02.log`**, has inode time November 7,
14:47. It reports 256-KiB NVMe transfers, four queues and active ext2 root, with
no error/panic records. Numbered logs are exclusive per boot: `kernel-00.log` and
`kernel-01.log` are retained November 4 logs, not this run. Select logs by inode
timestamps/inventory rather than assuming slot zero is current.

`/recovery/bin/fsbench` created and overwrote a new 4-GiB file, verified both
patterns twice, and synchronized data and the parent directory. Native timings:
create+fsync **15.071414 s**, overwrite+fsync **13.894683 s**, read-only passes
**5.277245/5.083313 s**. These are one native consumer-SSD sample on four N100
cores, not a matched comparison with the two-vCPU Ryzen/QEMU tests.

Clean Tunix reboot returned to Linux without manual reset. Linux independently
verified every persisted byte of the final pattern (SHA-256
`99632fb4f5cd62501b14e559e5d6768d534bf97b171a810b540854cd2bb6bff5`),
and offline e2fsck passed before and after retiring the benchmark file. The digital
benchmark log, selected current kernel records and filesystem checks are retained
in `build/linkr/storage-followup-results.txt`; deployment/preflight summaries are
beside it. Captures, benchmark data, rollback copies and transfer staging were
removed. The updated payload remains installed; the machine was left in Linux.


## Scheduler-managed kernel workers (2026-11-09)

The worker migration diagnostic completed timed sleep and CPU handoff for all
16 affected worker instances on this four-core board: four NVMe queue workers,
two xHCI workers, ACPI work/notification, log notification, managed and platform
IOMMU fault consumers, device cleanup and four process reapers. Both VT-d units
remained active. USB shell typing worked and a 64-MiB HTTP transfer persisted
to ext2. Clean Tunix reboot returned to Linux; offline e2fsck passed and Linux
verified SHA-256
`281e519df3077b557c6b03f5da83c4e8d397219259615dd7c3308f89cae8f2a6`.
This was functional hardware coverage, not a controlled throughput comparison.
No physical USB disconnect/reconnect or injected physical IOMMU fault was tested.

The production payload was then reinstalled with `WORKER_MIGRATION_TEST=0`;
all 84 bundle entries and offline filesystem checks passed. The machine was
left at the normal Tunix shell. Compact installation/readback records live in
`build/rtl8169/worker-*-20261109.json`; temporary captures and transfer payloads
were removed after transcription. See [thread affinity](thread-affinity.md)
for retained CPU-local workers and narrow BSP control scopes.

## IPv6 and DHCPv6 endpoint qualification (2026-11-11)

The AZW N100 ran `83c98bb` with GCC full LTO, the reviewed VT-d handoff,
`rtl8169-drv`, USB input and its NVMe/ext2 root. Payload SHA-256 was
`73b06ce8e5a076ca778cb364524c0791fd13819d43751fbfd69f97c5cc7d26cb`.
Linux verified all 89 installed entries and clean offline ext2 checks before
and after deployment. Linux remained the default GRUB entry; Tunix used one-time
selection and retained the previous EFI payload for rollback.

The real LAN advertised `fd00::/64` and RDNSS `fd00::1`, with no DHCPv6 M/O flags.
Tunix completed link-local/SLAAC DAD, installed the advertised prefix/default
router and resolved public AAAA records through RA-provided DNS. Native tests
passed 64-byte and 2500-byte UDP echo (including source fragmentation, receive
reassembly, peek/truncation and source metadata), scoped link-local UDP, and
three full-MTU ICMPv6 echoes with no loss. Both IPv4 and IPv6 downloaded 64 MiB
repeatedly through the physical Realtek NIC and native Linux TCP peer.

A temporary Ryzen-host DHCPv6 responder answered only this N100's exact DUID;
it sent no RA and changed no router or host network policy. Information-request
DNS/search publication, Advertise/Request IA_NA acquisition, DAD and actual
leased-source UDP/TCP traffic passed. Suppressed renewals forced a successful
Rebind. Release completed asynchronously, followed by fresh acquisition. A short
lease with withheld Renew/Rebind replies became deprecated, expired, withdrew
its address and learned search/DNS policy, and restarted discovery. SLAAC and
RA DNS remained usable. The final scripted run reported zero failures; no
kernel/network source corrections were needed during this qualification.

A 64-MiB HTTP file saved on the leased IPv6 path survived clean ACPI reboot.
Linux verified SHA-256
`85fa2ab145e9f14a0b4d71ad280bc71189f85fb02ae7d3156638bb7e2d2e5063`,
all 89 OS manifest entries and clean `e2fsck -fn`. Protocol counters, native
transcripts, file readback and build identity are retained under
`build/ipv6-native/`; transcribed screenshots and obsolete transfer staging are
removed after verification. This qualifies this board's controlled endpoint
paths, not arbitrary NICs, a production DHCPv6 server, prefix delegation or
broad public-Internet interoperability/performance. A small public HTTP check
is recorded below.

A second clean native boot repeated UDP, RA DNS and six HTTP transfers without
functional failures. Both boots refused common-TSC qualification (local CPU
qualification failed on CPUs 1/3, then CPU 3) and selected ACPI-PM reference
reads. These runs therefore qualify network functionality with clock fallback;
they do not add required-WAITPKG/common-TSC performance evidence. Do not bypass
the admission checks to improve a benchmark. Investigating the repeatable local
clock refusals is separate follow-up.

Sequential 64-MiB discard measurements used the same N100 client and Ryzen Linux
HTTP peer over the existing Ethernet/Wi-Fi LAN, without CPU pinning or concurrent
builds. Linux had three samples per family; Tunix had six across the two boots:

| Client | IPv4 median | IPv6 median |
| --- | ---: | ---: |
| N100 Linux | 5.313 s | 5.099 s |
| N100 Tunix, ACPI-PM fallback | 6.731 s | 7.111 s |

These consumer-LAN observations include Wi-Fi variation and the reference-clock
path; they do not isolate the cause of the remaining gap or measure maximum
NIC/stack throughput. A public IPv6 hostname HTTP fetch from
`http://deb.debian.org/debian/README` also passed: 1198 bytes matched an independent
Linux IPv6 fetch, SHA-256
`a0c66a1fe046f008b6db9584d05347dd8ded2b78250851b61d3861c213ac361e`.
Temporary DHCP/DNS/HTTP peers and native test files were removed afterward;
the installed profile retains ordinary SLAAC/RA DNS and the Linux default boot.

## VM compressed paging (2026-11-12)

The full-LTO ext2-root profile passed real userspace compression/refault and
fork/COW checks: 227 page-outs and 53 restores, with concurrent hot readers.
USB input, Realtek HTTP transfer, v4 `top` accounting and clean ACPI reboot remained
functional. Linux verified persisted logs, matching downloaded bytes and a clean
offline ext2 check. Common TSC again refused admission; ACPI-PM fallback remained
active. This run does not add required-WAITPKG or sustained physical-pressure
performance evidence. See [compressed paging qualification](vm-compression-validation.md)
for payload identity, pool statistics, KVM pressure coverage and matched startup
measurements. Temporary native fixtures and captures are removed after readback.

## UUID-selected ext2 root and packaged userland (2026-11-19)

Commit `ddd6d8a` booted once through the installed UEFI entry with full LTO
and the N100 USB, Realtek and NVMe drivers. The temporary demo installation
used the existing ext2 filesystem UUID in a pass-1 fstab row. Mount inspection
confirmed a writable `disk0p3` root, devfs, devpts and embedded recovery.
Both VT-d units were active with DMA and interrupt remapping. The USB console
accepted a login and launched zsh 5.9.2.

Native GCC 15.2 compiled and ran a C program. CMake, htop, curl and OpenSSL
reported their versions. The Realtek link negotiated 1 Gbit/s full duplex,
obtained an IPv4 address via DHCP and downloaded a 1 MiB file using curl.
After a clean ACPI reboot, Linux read the same SHA-256 from ext2 and completed
all five offline e2fsck passes. The previous Tunix installation was restored,
a second offline check passed, and GRUB's one-time selection was empty.
Dirty-volume repair remains covered by disposable VM tests.

## Standalone USB root with VT-d (2026-12-03)

The production live USB initially halted in the VT-d handoff while containing
`00:1f.5` (`8086:54a4`, Intel SPI flash). Linux reported that its firmware
BAR at `0xfe010000..0xfe010fff` had no compatible PCI window. The firmware
reserved that address range, and Linux relocated the BAR before binding its
[SPI driver](https://github.com/torvalds/linux/blob/master/drivers/spi/spi-intel-pci.c).

Tunix now leaves a measured BAR in the firmware ledger when the reservation
covers the entire aperture and the contained endpoint has no runtime driver.
Tunix still verifies that bus mastering is disabled before probing. The
firmware aperture supplies neither an endpoint resource token nor DMA
authority. Runtime controllers still require routable, exclusively owned
BARs before enrollment.

With only the USB EFI loader replaced, the same GParted-grown stick booted
via the F7 firmware menu. Both VT-d units enabled default-deny DMA and
interrupt remapping. Both xHCI controllers completed remapped IRQ tests.
Linkr keyboard input logged into zsh, `lsblk` showed only the Samsung USB
disk with ext2 `disk0p2` mounted on `/`, `df -h /` reported 119 GiB,
and GCC 15.2.0 ran. The full rebuilt image also passed the resize, login,
persistence and clean power-off fixture with both virtual IOMMU vendors.

## NVMe-root performance after the capacity changes (2026-12-03)

The installed production build reported `0.0.1-200ce0788ebe` and included the
PCI BAR fix subsequently committed as `b7ae59d`. The N100 ran each workload
sequentially with scheduler-managed workers, four physical cores, four NVMe
queues and a 1-Gbit/s full-duplex Realtek link.

| Native 4-GiB ext2 operation | November 7 | December 3 |
| --- | ---: | ---: |
| Create and fsync | 15.071 s | 9.623–9.634 s |
| Overwrite and fsync | 13.895 s | 7.954–7.955 s |
| Read and verify every byte | 9.219–9.408 s | 6.390–6.438 s |
| Read without verification, after two passes | 5.083–5.277 s | 1.330–1.354 s |

Both December repetitions used the earlier `fsbench profile` workload on new
files. The final reads can hit the page cache. Their process system CPU time
fell from 3.13–3.16 s to 1.29–1.31 s. The historical comparison spans intervening
VM, filesystem and scheduler changes. [Original native run](#canonical-cache-io-follow-up-qualification-2026-11-07)

Three 64-MiB HTTP transfers from the Wi-Fi-connected Ryzen peer to discard took
1.34–1.63 s (median 1.50 s, historical median 2.64 s). Peer Wi-Fi throughput
can vary. The wired IPv6 HTTPS comparison and loss counters are in the
[Realtek qualification](rtl8169-receive.md#native-post-fix-timing).

The existing Tunix benchmark binaries produced these N100 application baselines,
one sample per worker count. OpenSSL used 16-KiB inputs and elapsed time. C-Ray
used the 3840×2160 scene, 7-Zip used dictionary level 22, and Stockfish used its
six-second speedtest with a 128-MiB hash table.

| Workload | One worker | Four workers |
| --- | ---: | ---: |
| CoreMark, validated iterations/s | 24,311 | 96,595 |
| C-Ray render time | 2.300 s | 0.682 s |
| 7-Zip compress / decompress, KiB/s | 4,418 / 39,515 | 17,877 / 155,775 |
| Stockfish, nodes/s | 507,953 | 1,802,698 |
| OpenSSL AES-128-GCM, decimal GB/s | 4.61 | 18.12 |
| OpenSSL ChaCha20-Poly1305, decimal GB/s | 0.85 | 3.40 |
| OpenSSL SHA-256, decimal GB/s | 1.84 | 7.35 |

In three ten-second interbench trials with four CPU burners, Video met
99.8–100% of deadlines with a median per-run mean latency of 0.030 ms. One
trial reached 16.685 ms. X-style work met 45.0–48.2% with a median mean of
20.465 ms and an observed maximum of 80 ms. These are physical N100 baselines.
The earlier [Linux/Tunix interbench comparison](app-benchmarks.md) used two
Ryzen guest CPUs. Raw native logs are in `build/n100-perf-20261203/results/`.
