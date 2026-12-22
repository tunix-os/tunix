# Native display bring-up

## Ownership and lifetime

The kernel owns early and fatal output, device admission, IRQ and DMA leases,
and retirement. Each admitted GPU gets a driver process. Keep unsafe mixed
register pages and Intel GGTT updates behind checked device-provider operations.
Discover assignments and connectors at runtime. The firmware graphics
reservation established on the N100 is evidence for preserving scanout, not a
general-purpose DMA grant.

Signed init delegates the bootstrap console. In graphical sessions display-srv
handles seat and output policy. The enrolled renderer presents directly to the
driver under its scoped lease.
Terminal-srv retains the canonical VT state and draws into a shared pixel
surface. Its enrolled presentation queue reaches the driver directly. Separate
rights to inspect, render, present and modeset. A presentation identifies its
output generation. Command consumption, permission to reuse backing, and vblank
are distinct events. Discover capacity, charge actual buffer bytes, coalesce
damage under pressure and keep workers scheduler-managed.

The handoff progresses from firmware-owned to prepared to visibly committed.
Preparation preserves the firmware picture. Retire old backing only after the
new scanout is confirmed and the old device reads have ended. Before that
boundary, abort preparation and keep the existing console. Afterward treat GOP
as stale unless the active scanout is explicitly verified. For panic output,
prove a prevalidated CPU-writable active surface on Intel. A virtio surface can
require queue progress for transfer and flush; test host-visible pixels with
userspace stopped before promising post-takeover fatal output. Until qualified,
preserve the firmware-only diagnostic boot as a separate recovery choice.

The terminal embeds the pinned Fira Code 6.2 regular strike and its SIL Open Font License. Use ordinary monospaced glyphs for the cell grid; programming
ligatures would require a separate shaping and cursor policy.
[Upstream Fira Code](https://github.com/tonsky/FiraCode)

See the [terminal screen contract](terminal-screen.md), [Intel display](intel-display-reference.md),
[QEMU virtio GPU](https://www.qemu.org/docs/master/system/devices/virtio/virtio-gpu.html),
[Linux KMS](https://docs.kernel.org/gpu/drm-kms.html) and
[Intel display documentation](https://docs.kernel.org/gpu/i915.html).

## Intel display driver port (G4/G5) {#intel_display_port}

IG0 captured the N100 reference and exercised the offline decoders. See the
[hardware evidence and replay commands](intel-display-reference.md) and the
[shared display qualification](display-portability-audit.md#display_portability_gates).
IG1 uses requester-specific Alder Lake-N resource discovery during the physical
VT-d handoff. The first native qualification preserved the firmware console
through to a working shell. IG2 adds the signed userspace driver and idle
surface bindings. IG3 uses the inherited plane for the terminal and TVVT/Pixman.

Build one `intel-gpu-drv` per admitted device. The first backend targets the
Xe_LPD display block used by Alder Lake-N. Linux v6.12 maps Alder Lake-P/N
to a shared display descriptor, selects stepping workarounds, then reads
hardware fuses to refine the available pipes and features. Keep those three
operations together. Record qualification by display IP, stepping, output
transport and feature. The N100 supplies a test result and replay data.
[Upstream device selection and runtime discovery](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/display/intel_display_device.c)

### Upstream code and runtime inputs

Use Linux v6.12 (`adc218676eef`) as the reproducible source baseline for this
audit. At import, compare with the N100 Linux driver and subsequent upstream
fixes affecting the chosen path. Keep a manifest of imported files, symbols,
commits, SPDX identifiers or original license text, and local changes.
Keep upstream names, hardware calculations, ordering, posted reads, waits and
workaround predicates recognizable. Adapt PCI resources, MMIO access, delays,
locking, buffer ownership and events at their Tunix boundaries.

| Area | Port from Linux | Obtain on the running machine |
|---|---|---|
| PCI and graphics memory | PCI core resource discovery, x86 Intel early stolen-memory ops, i915 GGTT probe, PTE encoding and invalidation selection | Assigned BAR start, length and flags, GMS/GGMS fields, stolen-memory base, scoped DMAR reservations and firmware memory map |
| Display resources | i915 device/stepping descriptors, register headers, runtime fuse decoding and power-well dependencies | Enabled pipes, port and feature masks, current power and clock state |
| Board wiring and sink | OpRegion/VBT child-device parsing, GMBUS/DDC and DP AUX helpers, EDID and DP capability decoding | Board-routed ports, PHY/encoder or bridge, connected sink, timings and link capabilities |
| Firmware takeover | `intel_modeset_setup_hw_state`, `intel_initial_plane_config` and the selected plane implementation | Active routing, format, tiling, stride, offset, surface and timing. Read firmware state in Tunix before changing it. Linux's post-modeset state is a separate reference. |
| Mode changes | Atomic check/commit phases, PLL/CDCLK, bandwidth, watermarks, DDI/PHY, HDMI or DP link setup, hotplug and stepping workarounds | Feasible configuration for the requested mode given live links, active outputs and shared resources |

The GGTT illustrates the distinction. On this family the register BAR's GGTT
window starts at an architectural 8 MiB offset. The table length comes from
GGMS, and the CPU-mappable aperture length comes from its separate PCI resource.
Use the upstream formula for each quantity. In PCI core, carry the assigned BAR
extent through to the driver. For retained firmware scanout, obtain a trustworthy
extent from resource enumeration or firmware handoff. One UEFI option is to
carry the PCI I/O protocol's BAR resource descriptors through the bootloader
before ExitBootServices and reconcile them with the live PCI identity and BARs.
A root bridge window only bounds the BAR. The existing BAR-sizing helper requires a quiescent
device. Defer takeover when the live extent cannot be established.
[Linux GGTT probe](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/gt/intel_ggtt.c#L1134-L1238) ·
[PCI enumeration](https://github.com/torvalds/linux/blob/v6.12/drivers/pci/probe.c) ·
[Stolen-memory discovery](https://github.com/torvalds/linux/blob/v6.12/arch/x86/kernel/early-quirks.c#L514-L561) ·
[EDK II PCI I/O protocol](https://github.com/tianocore/edk2/blob/master/MdePkg/Include/Protocol/PciIo.h)

### Implementation and qualification

| Stage | Deliverable and gate |
|---|---|
| IG0 — Reference and replay | Pin the upstream inputs and record the N100's Linux build, EDID, VBT, display state and firmware versions. Capture Tunix's inherited GOP state separately. Compare ported decoders and mode calculations with upstream results on identical inputs. Include a second upstream PCI ID in the family and fixtures with a smaller GGTT, moved BARs, fused-off pipes and different connector routing. |
| IG1 — Intel resource discovery | Use the cleanup's per-requester resource records. Port the upstream Intel PCI/stolen-memory and GGTT probes, reconcile scoped reserved ranges with the boot memory map, and qualify firmware scanout preservation. Replay moved BARs, varied GGMS and absent or multiple RMRRs, including refusal where ownership is ambiguous. |
| IG2 — Driver and bindings | Package and endorse `intel-gpu-drv` against the driver ABI. Port the Intel accessors and GGTT binding rules. The kernel admits, pins and binds each surface once, then retains that binding until hardware has retired its reads. Confirm isolation and the firmware picture before enabling plane writes. |
| IG3 — Inherited mode (G4) | Follow upstream hardware readout and initial-plane reconstruction. Bind a compatible linear XRGB8888 back buffer and arm the known plane at the existing timing. Verify latched state and visible pixels with Linkr, then run terminal-srv and TVVT/Pixman. An unsupported inherited format or incomplete resource claim leaves takeover uncommitted. |
| [IG4 — Native modeset (G5)](intel-display-reference.md#ig4-native-timing-selection) | Port the dependency closure for the detected output, including clock/power prerequisites, and test two advertised modes, invalid requests and hotplug. Use the upstream DMC loader's platform/stepping selection when enabling display power states. Package the required upstream `linux-firmware` files under `/lib/firmware/i915/` with version, digest and redistribution notices. Qualify missing firmware with the affected feature disabled where upstream permits. |
| [IG5 — Recovery and performance](intel-display-reference.md#ig5-recovery-and-presentation-cost) | Exercise driver loss during a pending flip, sink loss, warm/cold boots and physical fatal output on the current scanout. Verify TVVT/Waybar, USB, NVMe and networking. Compare idle CPU, missed vblanks, bytes copied and kernel entries per flip on the same output and mode. Repeat virtio display tests on virtual Intel and AMD IOMMUs. |

Follow the ordering of the [i915 display probe](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/display/intel_display_driver.c#L435-L478)
through [hardware state readout](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/display/intel_modeset_setup.c)
and [initial plane setup](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/display/intel_plane_initial.c).
Bring up power domains before accessing their registers, and separate the
read-only survey from the parts of upstream setup that sanitize hardware.
For firmware selection use the [DMC loader](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/display/intel_dmc.c)
and the redistribution entry for each binary in [linux-firmware](https://gitlab.com/kernel-firmware/linux-firmware/-/blob/main/WHENCE).

### Fast path and register ownership

Use upstream register definitions to classify the **whole MMIO page** and the
effects of its reads and writes. Linux's in-kernel display code supplies the
register semantics. Tunix determines which operations its process-bound device
grant can delegate. Map qualified pages directly with appropriate permissions.
Keep GGTT updates, DMA authority, IRQ routing and retirement in the kernel.

On the initial family the plane control, stride and address-bearing surface
registers share a page. Start with one checked arm operation using a prebound
surface handle and the active output generation. Apply the required register
sequence inside that operation. Ordinary drawing and damage submission go
directly from renderer to driver using shared memory. Existing bindings span
frames. A future hardware submission path may eliminate the flip crossing
when hardware confines its commands and addresses to the admitted resources.
[Plane registers](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/display/skl_universal_plane_regs.h) ·
[Upstream plane arm sequence](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/display/skl_universal_plane.c#L1500-L1533)

Keep quirks in the subsystem that implements the affected operation, with an
upstream reference or documented erratum and its narrow match. A new board
using a supported configuration should need qualification alone. Additional
Intel display IP or link transports can add the corresponding upstream backend.
Intel render-engine submission and Mesa Iris/EGL are a follow-on after native
scanout. GuC/HuC firmware can be selected when a supported engine needs it.
