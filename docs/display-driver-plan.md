# Native display bring-up

The first client is the physical text console. Target Q35/OVMF with the 2D
virtio-vga device. The @subpage graphics_render_plan "VirGL, EGL and Wayland implementation plan" records the subsequent QEMU work.
The [display portability cleanup](display-portability-audit.md) precedes G4/G5.

| Stage | Deliverable | Gate |
|---|---|---|
| G0 | Record the firmware-owned console on one virtual GPU. Exercise an interactive high-resolution GOP boot and the independent diagnostic fatal path. | Verify the PCI display inventory, accepted geometry and actual screen pixels. Inject an NMI with serial disabled. |
| G1 | Define native output discovery, mode test/commit, primary scanout buffers, damage, completion and lease revocation. | Reject stale generations, out-of-range damage and unauthorized commits. Exercise allocation failure, disconnects and in-flight retirement. |
| G2 | Implement virtio-gpu-drv with protected DMA, discovered virtqueues, display info and optional EDID. Create and attach linear resources, transfer dirty regions, select scanout, flush and retire. | Pixel-check corners, stride and channel order, partial damage, resize, lost completions and driver restart. |
| G3 | Add CPU rasterization in terminal-srv with Fira Code, grayscale antialiasing, configurable size, glyph cache and damage batching. Preserve existing cell widths, UTF-8 coverage, cursor shapes, PTYs and line discipline. | Test interactive shell, Vim, htop, VT switch, SIGWINCH, independent PTY sizes and driver restart. Measure scroll CPU, transferred bytes, notification rate and input-to-visible latency before enabling demo by default. |
| G4 | Port i915 discovery, firmware-state readout and primary-plane adoption. Present a Tunix surface at the inherited timing. | Verify PCI/VT-d ownership, GGTT bindings, latched scanout and actual terminal/desktop pixels. |
| G5 | Port i915's atomic modeset, output and hotplug paths for the qualified display IP and link type. | Exercise two advertised modes, rejected modes, sink loss/return, driver restart, cold and warm boots. Recheck USB, NVMe and networking. |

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

See the [terminal screen contract](terminal-screen.md), [N100 survey](n100-hardware.md),
[QEMU virtio GPU](https://www.qemu.org/docs/master/system/devices/virtio/virtio-gpu.html),
[Linux KMS](https://docs.kernel.org/gpu/drm-kms.html) and
[Intel display documentation](https://docs.kernel.org/gpu/i915.html).

## G0 qualification

Run `make -j32 test-gpu-firmware-baseline` on the 9950X. The target boots two
snapshot VMs sequentially with the forked QEMU, Q35, KVM, OVMF and one 2D
virtio-vga. QMP checks all PCI buses for a single display controller matching
the fixture. Demo continues to use its existing launch configuration.

The interactive run admitted a 1920×1080, 32-bit GOP framebuffer with 7680-byte
pitch and 240×67 whole text cells. QMP screen pixels confirmed shell output
and colored UTF-8 glyphs after emulated keyboard input. The diagnostic GRUB
profile deliberately selected 800×600. It reached PID 1 without a serial
device, then a QMP-injected NMI produced a stable vector-2 fatal screen.
These measurements qualify firmware scanout before takeover.

`build/gpu-baseline/interactive/` contains the PCI inventory, guest GOP geometry,
shell PNG, serial transcript and launch record. Each diagnostic run writes a
separate directory under `build/gpu-baseline/diagnostic/` with its command, image
hash, timed screenshots, decoded text and verdict.

G1 specifies the [native display contract](display-contract.md).
Run `make test-display-contract` for the owner-side admission tests.

## Virtio GPU qualification

`virtio_gpu=1` requests the reviewed virtio-vga handoff on Q35. Init launches
one signed driver per admitted device. The kernel owns PCI configuration, MSI-X,
reset and IOMMU mappings. The driver maps the notify page and its DMA arena.
The control queue has bidirectional DMA and the GPU can only read the pixel
pages. Reset acknowledgment removes queue bindings before the grant is retired.

Run `make -j32 test-virtio-gpu-guest IOMMU_TEST_VENDOR=amd` and repeat with
`IOMMU_TEST_VENDOR=intel`. The self-test driver uploads an odd-width surface,
updates an edge pixel, switches to a differently sized surface and retires
the displaced resource. It then abandons a published request. PID 1 kills and
restarts the owner through its original scope. QMP checks every RGB pixel of
the replacement driver's scanout. The separate `test-virtio-gpu-pixels` test
inspects intermediate frames with nonidentity VT-d mappings.

Production discovery keeps firmware output visible. Only qualification images include a pattern producer. The guest fixture enrolls PID 1 as a separate renderer. It writes a full
pattern followed by 32 one-pixel edits to shared RAM. QMP verifies the final
frame created by the second driver incarnation. The renderer writes directly
to an admitted range of DMA pixel pages. Queue descriptors and reply memory
stay private. Each endpoint writes its own notification page and maps the
other's read-only. The renderer measures submission through fenced completion.
These fixture timings include scheduling and emulation.

The driver offers a page-aligned range through its operating grant and an
accepted supervisor connection. The kernel excludes queue pages and overlapping
offers and zeroes the range before publication. Attachment checks the recipient
process and executable image. Fork inherits inert pages. Explicit driver
withdrawal and device retirement replace live aliases before backing reuse.
A cooperative renderer can relinquish its mapping after draining local pointers
to release its VA and reservation charge immediately.

A relinquished identity
cannot reattach. The fixture exercises each of these paths. The production driver enrolls an enabled connector at its advertised dimensions.
An idle discovery connection consumes a descriptor and a poll record. An
admitted output owns one scheduler-managed worker. The first full presentation
selects the scanout; discovery and resource preparation preserve the firmware
image. Terminal-srv is the renderer for the QEMU demo.

Run `test-virtio-gpu-production` for a pixel comparison using the production
driver and a qualification init. Run `test-virtio-gpu-guest` for additional
resize, sparse damage, interrupted submission and restart coverage. Select
`IOMMU_TEST_VENDOR=amd` and `intel` in separate runs.

The GPU publishes a private `display` discovery endpoint. Init uses its
supervision scope and a nonblocking connect to read the startup inventory.
The driver checks the kernel's supervisor or delegated-terminal attestation
and exact provider incarnation on each accepted connection. The guest test checks the inventory
and also tries the lookup from a fork child.

A refresh validates all damage before submitting any transfer. It groups
transfers by available descriptor pairs, decides whether to kick once per
batch, and drains all transfer fences before flushing. It combines flushes when the
bounding rectangle costs no additional pixels, and batches separate flushes for
sparse damage.
A ready batch drains without reading the clock or parking.

## G3 console qualification

`make demo` selects protected virtio-vga scanout on Q35 with an IOMMU.
`make demo QEMU_GPU=0` keeps the firmware console. Terminal-srv keeps its
canonical cells across driver restart. Init explicitly delegates the new
driver incarnation and the first fenced presentation redraws the active VT.
The single-console bootstrap selects the first supervised GPU and an enabled
connector. `displayctl` supports live pixel modes on that output. See
[console modesetting](terminal-screen.md) for the CLI and graphical qualification.

Run `test-terminal-gpu-apps` with a populated AHCI demo root. It boots a
snapshot, checks retained Fira Code pixels across restart, exercises logical
VT resize and foreground SIGWINCH alongside an independently sized PTY, and
uses the keyboard to edit in Vim and enter htop Setup. The scroll fixture
uses an ordinary child to avoid init's diagnostic output bypass. It samples
terminal process CPU time and counts presentations and damaged pixel bytes
around 128 lines. Key-to-visible timing includes QMP injection and pixel capture.

At 1920×1080 with a 16-pixel strike, the two-vCPU Ryzen 9950X KVM fixture
used host CPUs 1 and 2 on one LLC, with QEMU helpers on 0, 8, 16 and 24.
It presented 24 batches comprising 10,670,400 damaged bytes during that workload.
Terminal-srv consumed 15.46 ms with virtual AMD-Vi and 15.37 ms with virtual
VT-d. Submission rates were 1,378/s and 1,382/s respectively. The VT-switch
key-to-screendump upper bounds were 14.98 ms and 15.15 ms. These single-run
measurements include emulation and host scheduling; the fences do not measure
monitor refresh or physical scanout latency.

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
