# N100 physical-platform preparation

Read-only survey on 2026-10-29, at tunix `36ae568`. This machine and the Ryzen
9950X are both active development hosts. This report concerns the actual N100
platform; [Intel VM validation](intel-validation.md) records the separate KVM
qualification. USB/input implementation is explicitly deferred to the next project.

**The diagnostic profile reaches userspace; physical DMA protection remains unqualified.**
On 2026-10-30 the screenshot-first UEFI boot completed after adding checked AML
ECAM access and read-only firmware views. See [physical diagnostic results](diagnostic-uefi.md#first-complete-physical-diagnostic-boot).
The successful boot used the reference common clock; native WAITPKG execution
still needs common-TSC/CPL3 qualification.
The initial survey reproduced an early ACPI parser rejection. The preparation
changes below fix that rejection and extend VT-d format handling. Physical AML
execution and device ownership/handoff remain unqualified.
The observations below are inputs to generic mechanisms and bounded quirks,
not permission to replace firmware discovery with N100 addresses or device IDs.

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
| `00:1c.0` → `01:00.0` | Realtek RTL8168h/8111h `10ec:8168`, revision 15 | Existing tunix 82574L driver does not match |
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

## Intended implementation order

1. **Boot foundations:** fix MADT placeholder handling with synthetic regression
   fixtures; add capability-based HPET exclusion and PM-timer tests; cover high
   GOP/BAR addresses and explicit diagnostic output. Preserve BIOS/OVMF, active
   PCID, required WAITPKG and masked-fallback regressions.
2. **Physical ACPI qualification:** add phase/path diagnostics and bounded replay
   fixtures for exercised AML/resource patterns, then qualify the live interpreter
   on the board. Require complete root/resource discovery and correct SCI handling;
   discovery-only failure must remain distinguishable from hardware initialization
   failure after writes. Preserve firmware `_OSC` ownership.
3. **Generic VT-d formats:** admit reviewed DMAR revision-2 records, select 39/48-bit
   table walks from CAP, validate addresses/queue formats, and exercise both depths
   with the QEMU fork. Include two units, IOAPIC ownership, DMA/IRQ, queue pressure,
   revoke and containment tests; keep AMD-Vi regressions.
4. **Physical ownership and admission:** design explicit RMRR/graphics preservation,
   unknown-requester containment, modern capability states and ACS transitions.
   Prove alias/group closure before narrowing refusals. Introduce a physical
   provider through the existing takeover protocol, separate from Q35. Observed
   addresses and Linux groups are comparison data, never authority.
5. **Controlled board qualification:** use a separate GRUB entry or removable EFI
   image, embedded root and visible framebuffer checkpoints. First establish CPU,
   memory, clock and complete ACPI/PCI diagnostics without grants; then qualify
   protected DMA/interrupt activation with the reviewed provider. Preserve the
   working Linux installation and collect actual cold-boot handoff state. USB,
   NVMe/Realtek drivers and network layers remain separate implementation work.

Completion of this survey does not authorize or certify a physical DMA grant.
No host boot entry, firmware setting or physical device configuration was changed.
The kernel changes are tested below; physical deployment remains separate.


## First physical boot and handoff boundary

The initial image must use the embedded root, `AHCI_BOOT=0`,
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
USB input and native storage/NIC drivers remain separate work.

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
   board's xHCI, graphics, NVMe, WiFi, Realtek and accelerator currently lack those
   providers. USB driver implementation is deferred, but xHCI ownership cannot be
   omitted from a whole-unit DMA handoff.
5. **Transactional activation.** Reserve all extents/backing before mutation;
   establish all-unit/group closure before modifying the first engine; coordinate
   SCI/IOAPIC transition through the existing protocol. Failure after mutation
   retains state and backing and stops. No partially protected fallback or reuse
   is permitted. Only then may reviewed per-device grants be enabled.

These are unresolved physical evidence/provider requirements, not requests to
weaken the existing gates. The captured Linux state and QEMU results cannot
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
