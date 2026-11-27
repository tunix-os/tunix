# Platform adapters and controller protocols

Keep controller register protocols separate from board policy and generic IOMMU
mechanisms. A quirk must have a bounded hardware match, an explanation of the
register/firmware behavior it handles, and explicit failure behavior. A chipset
ID is not a substitute for discovery, resource ownership or DMA isolation.

| Location | Responsibility |
| --- | --- |
| `kernel/drivers/storage/nvme_handoff.cpp` | Normal NVMe shutdown/disable with bounded polling |
| `kernel/drivers/usb/xhci_handoff.cpp` | USB firmware semaphore transfer and controller stop |
| `kernel/drivers/timer/hpet_handoff.cpp` | HPET interrupt gating with counter/routing preservation |
| `kernel/drivers/handoff/internal.hpp` | Shared checked register reads and retained transition state |
| `kernel/iommu/q35_handoff.cpp` | Reviewed virtual-platform handoff used by normal boot and labs |
| `kernel/firmware/pci_inventory.*` | Exact board inventory and reviewed assigned BAR sizes |
| `kernel/drivers/display/intel_stolen.cpp` | Pure graphics configuration/layout/GGTT validation |
| `kernel/drivers/display/intel_gop.cpp` | Live reserved-memory and framebuffer qualification |
| `kernel/pci/controller_survey.cpp`, `kernel/iommu/dmar_survey.cpp` | Read-only physical evidence collection |
| `kernel/iommu/dmar_handoff.cpp` | Retained whole-board resource claims and controller/firmware handoff |
| `kernel/drivers/usb/xhci/firmware_retirement.cpp` | Retire a halted controller with verified ECAM and BAR ownership |
| `kernel/iommu/ivrs_handoff.cpp`, `ivrs_survey.cpp` | AMD-Vi firmware evidence and admission for the survey |
| `kernel/iommu/` | Vendor engines, queues, scopes, takeover ordering and restricted page tables |

Keep device operations with their driver, resource arbitration in PCI and
remapper admission in the IOMMU subsystem. Record hardware observations in
the survey documentation. A firmware-specific match or inventory table belongs
with the policy that consumes it. Adding a machine never requires a directory
for that machine.

## Initial AZW MINI S / N100 qualification

`make diagnostic-uefi N100_HANDOFF=1` explicitly selects the experimental native
provider in the isolated diagnostic image. It requires UEFI, no hypervisor,
complete discovery and the exact reviewed 20-function inventory. Addresses are
read from firmware/configuration; the profile supplies reviewed lengths, not BAR
relocation or destructive sizing. Unknown, duplicate or missing functions refuse.
This is not an automatic policy for other Intel systems.

The complete board stays under boot-long kernel/firmware ownership. No physical
userspace device grant, reset/reuse proof, resource release or storage driver
activation is added. AML delivery/evaluation pauses across handoff and resumes
only after interrupt remapping. Active NVMe shuts down normally; xHCI requests OS
ownership without forcing BIOS release. D3hot LPSS functions stay asleep. Leaf
controllers stop before upstream bridges; PCI interrupt sources are masked and
HPET firmware message generation is disabled. The host/DRAM configuration function
is a narrowly reviewed BME exception, not a DMA domain: traffic using its requester
still has no present context and is blocked.

Only the graphics reservation receives identity mappings. Its live configuration,
reserved boot-memory coverage and GGTT/framebuffer translations must agree before
tables are published. Both units must finish handoff before either activates.
GPU ATS/PASID/PRI/SR-IOV and NVMe ARI controls must remain disabled. The preserved
requester cannot enroll as an ordinary DMA domain.

The firmware lacks DMAR's DMA-control platform opt-in assurance. The user approved
board-specific fail-stop qualification: unexpected firmware/SMM DMA or an uncertain
transition halts the system with translation and backing retained. This does not
prove every SMM path or qualify general device assignment. The temporary firmware
scanout arrangement will be replaced by a native graphics driver with explicit
Tunix service isolation. The first controlled native activation reached userspace
with both engines and IRQ remapping enabled and scanout intact; see
`n100-hardware.md` for register evidence and the remaining qualification limits.

## HPET interrupt containment

The reusable helper clears and verifies each timer's INT_ENB_CNF (bit 2),
preserving the general configuration, main counter and route. FSB_EN_CNF (bit 14)
selects delivery mode; it is not an independent interrupt gate. Intel message-only
timers can hardwire that selector to one. The initial N100 attempt incorrectly
required it to clear and safely stopped before VT-d activation.

The [HPET 1.0a specification, section 2.3.8](https://www.intel.com/content/dam/www/public/us/en/documents/technical-specifications/software-developers-hpet-spec-1-0a.pdf)
defines the interrupt gate. Intel's [Core M I/O datasheet, section 16.1.5](https://www.intel.cn/content/dam/www/public/us/en/documents/datasheets/core-m-processor-platform-i-o-datasheet.pdf)
documents the read-only message selector on timers 4–7; the N100 readback matches
that behavior. The helper relies on the standard gate, not a family-ID exemption.
Host sanitizer tests model immutable routing, stuck interrupt enable, failed reads
and writes, short mappings, and preservation of counters/comparators. Any failed
disable retains the transition and refuses activation.
