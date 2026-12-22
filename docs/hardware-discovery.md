# Boot hardware discovery

Tunix binds standard controllers by PCI class, uses their live capabilities to
select a transport, and resolves each requester against the firmware's remapping
tables. A new motherboard can use these paths without a new source directory.
Device IDs select implementations of device-specific registers. A firmware
fixup needs an observed protocol violation and a narrow match in the subsystem
that handles it. Keep raw surveys in the build directory. Preserve a minimal test fixture
when it reproduces a discovery or handoff failure.

## Resource and ownership flow

1. Enumerate ACPI roots, ECAM segments, PCI bridge windows and functions. Keep the
   catalog epoch and full segment/bus/device/function identity through acquisition.
   Validate all reported bus ranges for overlap within each segment before the
   first configuration read. Scan valid roots in firmware order. On a PCIe
   Configuration Request Retry Status completion, retry the vendor-ID read
   with Linux's exponential delay (1 through 32,768 ms). A device that remains
   unready leaves its root incomplete for handoff.
2. Select VT-d from DMAR or AMD-Vi from IVRS. Preflight whole units, endpoint
   obligations and active hardware state before retiring firmware. Check duplicate
   IVHD descriptions against live PCI configuration. Associate special interrupt
   sources and reserved memory with their firmware-reported owner.
3. Claim the register window required for a controller stop. For xHCI, the
   assigned BAR, MSI-X structures and controller capability chain establish
   which registers the driver can reach. Check routing and ownership before
   extending a claim. Size the full BAR with decoding disabled after the
   controller has stopped; restore decoding only after validating the claims.
4. Attach protected domains and allocate interrupt resources on each requester's
   remapper. Enable upstream forwarding after establishing the protected path.
   The disk survey finds its results volume by PARTUUID and checks the marker
   before writing, independently of USB port or controller enumeration order.

Unknown active DMA, conflicting special sources and unsupported reserved-memory
obligations can prevent handoff. A refusal during read-only planning leaves
firmware running. Once a change has been published, an uncertain retirement
retains backing and stops activation. The explicit Q35 fixture supplies emulator
quiescence evidence through fw_cfg. Untagged guests enter native preflight.

## Linux startup reference

These dependencies apply to cold boot on physical machines and virtual machines.
The links pin the reference implementation to Linux v6.12.

- **ACPI.** Early table discovery supplies MADT topology before the AML
  interpreter starts. The interpreter installs early embedded-controller support,
  loads the namespace, initializes objects and evaluates `_PIC` before PCI root
  discovery. Runtime event delivery follows handler installation. Tunix uses
  uACPI and its own OperationRegion ownership checks. Native PCIe hotplug and
  power-management control through `_OSC` remain deferred.
  [ACPI bus initialization](https://github.com/torvalds/linux/blob/v6.12/drivers/acpi/bus.c)
  and [PCI root attachment](https://github.com/torvalds/linux/blob/v6.12/drivers/acpi/pci_root.c).
- **PCI.** Scan functions on the current bus before following configured
  bridges. Interpret I/O and prefetchable bridge windows by their advertised
  width before reading upper registers. Firmware-assigned bus numbers and
  resources remain the starting point on physical machines. Linux also has
  allocation and reassignment paths beyond Tunix's current handoff providers.
  [PCI bridge probing and bus scan](https://github.com/torvalds/linux/blob/v6.12/drivers/pci/probe.c).
- **Local APIC.** Each CPU sets its task priority to exclude exception vectors
  and drains stale in-service interrupts before enabling local delivery.
  Tunix brings up SMP before device handoff and uses physical APIC destinations.
  The BSP selects a common local mode, respects the DMAR opt-out when enabling
  x2APIC, and preserves firmware-active x2APIC. Linux can coordinate switching
  to x2APIC with interrupt-remapper selection.
  [Local APIC setup and x2APIC selection](https://github.com/torvalds/linux/blob/v6.12/arch/x86/kernel/apic/apic.c).
- **VT-d.** Prepare queued invalidation on every DRHD, install all DMA roots,
  then enable translation. Flush hardware write buffers where required and
  complete root-switch invalidation before proceeding. Select one interrupt
  destination format across all units. Extended destinations require x2APIC,
  firmware permission and EIM on every participating DRHD.
  [DMA initialization](https://github.com/torvalds/linux/blob/v6.12/drivers/iommu/intel/iommu.c)
  and [interrupt remapping](https://github.com/torvalds/linux/blob/v6.12/drivers/iommu/intel/irq_remapping.c).
- **AMD-Vi.** Use IVHD descriptions and live capabilities to configure device,
  command and event tables. Invalidate cached translations after enabling the
  engine, using invalidate-all when advertised or separate device-table,
  interrupt-table and domain-TLB sweeps otherwise. Tunix requires a cold engine
  and a validated device handoff. Inheriting active tables from a previous
  kernel would need its own ownership and lifetime protocol.
  [AMD IOMMU initialization](https://github.com/torvalds/linux/blob/v6.12/drivers/iommu/amd/init.c)
  and [cache invalidation](https://github.com/torvalds/linux/blob/v6.12/drivers/iommu/amd/iommu.c).

## Coverage and limits

The survey regression changes the attachment between Linux and Tunix. With
`--extra-controllers`, the stick is on the ninth xHC for Tunix. It verifies
both ext2 reports, tests a PCI collision with an IVRS I/O APIC requester and
compares image digests on refusal. The untagged QEMU AMD model also exercises
native firmware refusal. Synthetic tests separately vary segment, address,
upstream bridge depth, capability offsets, MMIO above 4 GiB and device counts.

The VT-d display path supports the Intel graphics register layout implemented
in the display driver. Its firmware mappings require matching stolen-memory,
GGTT, RMRR and framebuffer evidence. AMD USB handoff identifies the firmware console when the framebuffer starts
at a unique decoded, prefetchable VGA-class BAR. It contains PCI bus mastering
and leaves scanout registers untouched.

The [9950X survey](hardware-survey-usb.md) records a native boot and a persisted USB report. Other active display layouts may need a different driver.

The RTL8168H optional driver requires the
supported MAC, complete isolation and a verified forwarding path. Nested
exclusive PCIe paths are supported; a shared subtree requires a separate
forwarding and isolation review.

See [controller protocols](platform-drivers.md) and the
[survey USB and native evidence](hardware-survey-usb.md).
