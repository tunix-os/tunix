# Intel display resource discovery and reference

IG0 establishes an offline reference for the Intel driver. The Linux collector
reads PCI sysfs, DRM connectors and i915 debugfs, discovering each card by its
bound driver and DRM minor. It does not map registers or change display state.

## N100 reference

Collected 2026-12-10 on Ubuntu kernel `7.0.0-48-generic`, build
`#48-Ubuntu`, with the Linkr HDMI sink connected.

| Input | Observed result |
| --- | --- |
| PCI and IP | Intel `8086:46d1`, PCI revision 00, display version 13 stepping D0, GT stepping A0. Linux exposed pipes A, B and C. |
| PCI resources | BAR0 begins at `0x6000000000` and spans 16 MiB. BAR2 begins at `0x4000000000` and spans 256 MiB. GGC `0x02c1` selects an 8 MiB GGTT window starting at `0x6000800000`. |
| Board routing | VBT version 1.0, BDB 256, 40-byte child records. Of ten slots, two were populated. Handle 4 routes HDMI-B to DDC pin 2. Handle 1 routes HDMI-A to DDC pin 1. Both have device type `0x60d2`. IGT 2.3 and the replay independently decoded the same VBT bytes. |
| Live KMS | HDMI-A-1 disconnected. HDMI-A-2 connected to DDI A / PHY A, pipe A. Primary plane 1A used XR30 with modifier `0x0100000000000008`. |
| Active mode | Linkr’s first EDID detailed timing and i915’s adjusted mode agreed on 1920×1080, 148.5 MHz pixel clock, totals 2200×1125 and 60 Hz. |
| Loaded firmware | DMC `i915/adlp_dmc.bin` 2.20, GuC `i915/tgl_guc_70.bin` 70.49.4, HuC `i915/tgl_huc.bin` 7.9.3. These are observations about the Linux installation. |

**Tunix firmware handoff, captured independently.** The retained native Tunix
USB boot log reports an 800×600×32 GOP framebuffer at `0x4000000000`, pitch
3,200 bytes. A separate Linux EFI boot-parameter survey reported 1920×1080
at that address with pitch 7,680. The previous Tunix GGTT survey counted
16,384 present entries with zero outside the admitted reservation and zero
missing framebuffer pages. The scanout backend reads the live plane on
each boot. [Native Tunix qualification](n100-hardware.md)

## Reproduce

Run the collector on an i915 Linux system with debugfs mounted and readable.
Retain the raw JSON outside the source tree.

```sh
sudo python3 tools/intel_display_reference.py > linux-display.json
python3 tools/intel_display_replay.py --compare-igt linux-display.json
make -j32 test-intel-display-reference
```

The comparison uses `intel_vbt_decode` from intel-gpu-tools. The offline test
uses the original Linkr EDID and the populated VBT general-definitions block
from the N100. It also exercises a synthetic ADL-N `46d0`, a relocated BAR,
a 4 MiB GGTT, disabled pipes, different routing, truncated VBT and damaged
EDID. The replay covers the first progressive base-block detailed timing.
PCI ID coverage here grants no additional devices permission to take over scanout.

| Captured file | SHA-256 |
| --- | --- |
| Whole debugfs VBT (9,216 bytes including trailing padding) | `ab18b0129bc16edc57f20bcba6cd91fdc2011aac83dffac20c8ec3fd15e06c54` |
| Linkr EDID (256 bytes) | `509a5d6d37da3ea836115cb160aeddc47d7a57a6b4cb6a973a8c207aad0b35c7` |

## Upstream inputs

Linux v6.12 commit `adc218676eef25575469234709c2d87185ca223a` is the
reference. The independent Python replay uses the ADL-N PCI IDs, hardware
field encodings and the calculations below. It stays outside the Tunix runtime.
The upstream v7.0 source still follows the same GGMS, pipe-disable and
progressive refresh calculations used here.

| Reference | Scope used in IG0 |
| --- | --- |
| [i915 PCI IDs](https://github.com/torvalds/linux/blob/v6.12/include/drm/intel/i915_pciids.h), [display device](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/display/intel_display_device.c), [registers](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/i915_reg.h) | ADL-N family and per-pipe DFSM disable bits |
| [GGTT](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/gt/intel_ggtt.c) | `gen8_get_total_gtt_size`, `gen6_gttadr_offset`, `gen8_gmch_probe` |
| [VBT layout](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/display/intel_vbt_defs.h), [BIOS parser](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/display/intel_bios.c) | VBT/BDB section extents, child record stride, handle, type, DVO port and DDC pin |
| [DRM modes](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/drm_modes.c) | Progressive case of `drm_mode_vrefresh` |

## IG1 firmware scanout preservation

The Intel backend recognizes the Alder Lake-N GPU ID family and locates a
single compatible system agent on the same PCI root. Its read-only probe
leaves the active display decoding throughout handoff.

| Evidence | How Tunix uses it |
| --- | --- |
| Assigned BARs and PCI command | Match the enumerated requester against live configuration. Reserve the 16 MiB GTTMMADR window and the GMADR aperture at their assigned addresses, plus the legacy I/O window when assigned. |
| MSAC and GGMS | Decode the aperture size from MSAC. The GGTT starts 8 MiB into GTTMMADR on this family. GGMS independently selects 2, 4 or 8 MiB of table entries. |
| GPU and system-agent stolen-memory registers | Require agreement on the locked, below-4-GiB layout, including data and translation-table sizes. |
| Requester-scoped DMAR RMRRs and boot memory map | Accept multiple disjoint, adjacent reservations in any table order when their union exactly covers the stolen range and firmware reserves each range. Missing coverage, gaps, overlaps or unrelated extents refuse preservation. |
| Boot framebuffer and live translations | Require a framebuffer inside this device’s assigned aperture. Inspect the decoded table read-only and check that all framebuffer pages are present and every present translation stays within the reservation. |

The aperture encoding follows the [Intel MSAC register description](https://edc.intel.com/content/www/us/en/design/publications/12th-generation-core-processors-datasheet-volume-2-of-2/multi-size-aperture-control-msac-0-2-0-pci-offset-60/).
The GGTT and PCI ID references are listed above. The companion IDs follow
the [coreboot PCI catalog](https://github.com/coreboot/coreboot/blob/main/src/include/device/pci_ids.h).

On the physical N100, Tunix reached a working USB shell with firmware scanout
intact. The GGTT at `0x6000800000` was 8 MiB with 16,384 present entries.
There was one scoped RMRR and zero outside, unsupported or missing framebuffer
entries. The host tests exercise relocated BARs, a second GPU ID, different
GGMS/MSAC values and split or invalid reservations. Physical qualification
currently covers the N100 configuration. Each individual RMRR must fit a
reserved descriptor in both boot maps. Additional Intel display IP families
require their own reviewed register descriptions and qualification.

## IG2 driver and surface bindings

Init uses the controlled GPU launcher for each enrolled requester. The
`intel-gpu-drv` executable and its endorsement ship in `tunix-drivers-base`.
The endorsement lists the supported Alder Lake-N devices. The launcher checks
the actual requester’s vendor and device IDs against it and verifies the
`intel-gpu` SDK contract before executing the image. The recovery image carries
a build-signed copy for boots without an installed package.

| Operation | Ownership and lifetime |
| --- | --- |
| Admit the driver | The kernel matches the exact boot-catalog record and its consumed VT-d handoff. The driver gets a process- and image-bound descriptor. |
| Bind a surface | Allocate and charge backing on demand. A checked, read-only VT-d window above the firmware reservations receives the backing. After queued invalidation completes, the kernel enters the approved IOVA into empty GGTT slots and verifies the posted writes. |
| Draw | The driver writes through its direct CPU mapping. The descriptor supplies neither an MMIO mapping nor a GPU command submission interface in this stage. |
| Release or close | Withdraw the CPU mapping, remove the idle GGTT entries, and wait for VT-d removal and a read/write-draining invalidation before reuse. An uncertain result retains the associated backing and quota and closes admission for the requester. |

IG2 qualified idle bindings with the firmware console active. The live
release conditions are covered under IG3 below.

The GGTT code adapts the PTE encoding and 64-bit writes from
`gen8_ggtt_pte_encode`, `gen8_set_pte` and `gen8_ggtt_insert_entries`
in Linux v6.12 commit `adc218676eef25575469234709c2d87185ca223a`,
`drivers/gpu/drm/i915/gt/intel_ggtt.c` (MIT, copyright 2020 Intel
Corporation). Linux v7.0 retains the same encoding and uncached Gen12
mapping rule for this path. Tunix supplies the VT-d lifetime, checks
the previously vacant entries, and reads back the writes. [Pinned i915 source](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/gt/intel_ggtt.c)

Use `make -j32 test-driver-contract` to check the signed driver and SDK note.
`make -j32 usb-hardware-uefi INTEL_DISPLAY_TEST=1` exercises the binding path
at startup. The driver must allocate a framebuffer-sized surface, write
through the CPU alias, retire it, and reject stale and malformed operations
before reporting ready.

The physical N100 passed the qualification build with VT-d and interrupt
remapping active. `ps` showed the supervised Intel driver after the tested
binding had retired. An ordinary shell invocation of its service entry exited
with status 77. The firmware console remained available through the probe and
clean reboot. QEMU production scanout also passed on virtual VT-d and AMD-Vi
with the VirGL profile enabled.

## IG3 inherited scanout

The Intel backend looks for an enabled primary plane on a pipe enabled by the
display fuses. It checks the live and programmed surface addresses against the
verified GOP aperture and requires the same linear XRGB8888 format, origin,
dimensions and pitch. A mismatch leaves the firmware console available. This
stage changes the surface address of a running plane. Its inherited clocks,
link and timing stay active.

| Path | Contract |
| --- | --- |
| Renderer enrollment | The signed driver publishes one fixed mode over the existing display protocol. The renderer receives CPU-only staging memory through the process-bound surface broker. |
| Frame submission | The driver snapshots and checks damage, copies it to the private inactive scanout, and requests a kernel arm. It updates the displaced buffer with the same damage after the latch fence so both buffers start the next frame with matching contents. |
| Hardware latch | The kernel writes back the new buffer, posts the surface register write, checks the live register and waits for a further frame count advance before allowing the old buffer to be reused. |
| Exit or failure | Closing the output restores the firmware surface before releasing the active binding. An uncertain update retains both possible scanout allocations, and the final grant close attempts firmware restoration. |

The readout fields and arm ordering follow the primary-plane path in Linux
v6.12 i915, especially `skl_plane_get_hw_state`,
`skl_get_initial_plane_config` and the plane arm sequence in
`skl_universal_plane.c` (MIT). The Tunix port changes only the address while
the existing plane remains enabled. [Pinned i915 plane code](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/display/skl_universal_plane.c)

The N100 used pipe A, 1920×1080 and a 7,680-byte pitch. The test pattern
appeared on HDMI at the new GGTT offset, and the firmware picture returned
after the test. Terminal-srv subsequently drew the interactive shell through
the Intel output. A separate ext2-root boot authenticated the disk-installed
driver, started the TVVT Pixman desktop and rendered typed text at the native
mode. Exiting the desktop returned to the text console. This qualifies the
inherited mode on that machine. Physical evidence for other Intel display
families and operation at newly selected modes remains for later stages.

## IG4 native timing selection

Use `displayctl modes` on the physical text console, then
`displayctl set-mode INDEX`. The index belongs to the current inventory
revision. The console resizes its grid and paints the new shared surface before
the driver requests a hardware switch.

| Boundary | Implementation |
| --- | --- |
| Route discovery | Decode the active transcoder's DDI. Match that port to an OpRegion VBT child and use the reported DDC pin and transmitter limit. |
| Monitor timings | Read checksummed E-DDC blocks through the bound device descriptor. The catalog includes base and CTA detailed timings, established and DMT standard timings, CTA video codes, and DisplayID Type I and VII detailed timings. Hardware candidates retain the full clock, porches and sync polarities. |
| Hardware admission | The display 13 combo PHY backend admits progressive 8-bit RGB within the live CDCLK, the link limit and the available display buffer. It calculates a combo DPLL configuration and single-plane watermarks using firmware memory-latency values. |
| Mode transition | Keep the active and candidate surfaces pinned together. Quiesce the plane, transcoder and DDI, program the checked clock and timing, then confirm the new live surface and advancing frame count. A failed transition attempts to restore the previous state before freeing either buffer. |
| Hotplug | A DDC watcher invalidates the catalog revision after two missed probes. Reconnecting the same sink retains the active scanout. A different sink retires the old session before the replacement catalog is published. |
| Firmware fallback | Retain the original GOP state as the release target, including its clock, timing, scaler and cursor. Unsupported routes and power configurations can continue to offer the inherited mode. |

The backend covers the already powered, single-output Alder Lake-N combo
HDMI/DVI path. Mode admission covers multiple aspect ratios and does not depend
on the dimensions selected by firmware. HDMI rates requiring SCDC scrambling,
DisplayPort and Type-C links, interlaced scanout, and simultaneous native
outputs require their own link and power support. Standard timings without a
matching DMT entry still need GTF/CVT generation. Console modes currently
return to GOP timing when presentation ownership ends.

The optional ADL-P/N display power firmware is packaged in
`tunix-drivers-base` under `/lib/firmware/i915/`. The firmware-free UEFI recovery
image exercises modesetting with the inherited power wells and display deep
idle disabled. The pinned payload versions and digests accompany the
redistribution notice. [Firmware provenance](../third_party/i915/README.tunix.md)

The MMIO sequencing follows [i915 transcoder configuration](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/display/intel_display.c),
[DDI power and buffer transitions](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/display/intel_ddi.c),
[combo DPLL setup](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/display/intel_dpll_mgr.c)
and [watermarks](https://github.com/torvalds/linux/blob/v6.12/drivers/gpu/drm/i915/display/skl_watermark.c).
The host tests use a real EDID and reordered VBT children, as well as synthetic
4:3, 5:4 and ultrawide timings. The GMBUS replay exercises device loss,
reconnection, segment addressing and a stalled bus. Run `make -j32 test-intel-modes`.

On the N100, the production driver enumerated 23 timings from the Linkr sink.
Linkr captured the live console at 1280×800 (16:10) and 1600×1200 (4:3).
The console reported 160×50 and 200×75 cells respectively. An out-of-range
mode index returned a stale-identity error and the next valid switch succeeded.
A separate checked binding switched to 1280×720 at 74.25 MHz and restored GOP.

The final firmware-free boot repeated the invalid request and switched
1600×1200 → 1920×1080 → 1280×800 in one terminal session. Host replay verified
loss and return handling. A physical HDMI cable cycle on the N100 produced
DDC loss and recovery events 10.06 seconds apart. Linkr captured the same
1280×800 console after reconnect, and the live session then switched to
1600×1200 and back to 1280×800.

## IG5 recovery and presentation cost

The private Intel display contract revision 4 adds `ARM_DIRTY`. Each binding
carries its own CPU write span. The driver includes the damage copied into
the displaced buffer after the last flip and the new damage copied before
this flip. The kernel checks the range against the live mode and writes back
only its cache lines. First use and timing changes still write back the
whole active image. Scanout memory and the IOMMU retirement checks remain
the same for both operations.

| Boundary | Recovery behavior |
| --- | --- |
| Driver exits while a flip is posted | The operation retains the lease through latch verification. Last close restores the firmware timing and surface before the old mappings are released. PID 1 can start a replacement and rebind the terminal. |
| Hardware cannot confirm retirement | Keep the possible scanout bindings and their DMA backing. Withdraw their writable CPU aliases. |
| Kernel stops on native scanout | Publish both possible fronts before changing hardware. Fatal output pins a complete descriptor without waiting for the display owner, stops peer CPUs, and writes a five-line banner into the possible live buffers and the firmware framebuffer. |
| Sink becomes unreadable | Withdraw the connection while retaining timing and ownership. Re-read EDID and republish when the sink returns. |

Temporary native fixtures are opt-in. Build the embedded shell with
`make -j32 usb-hardware-uefi INTEL_DISPLAY_RECOVERY_TEST=1` to send one SIGKILL
after a posted flip while the previous surface is still live. Value `2`
stops the kernel immediately after a non-firmware timing latches. Use a
disposable embedded shell for that fixture. Value `3` alternates whole-image
and dirty-span writeback on the same timing. It records completed flips,
cache-line bytes targeted by writeback, time in writeback, total arm time,
and frame-counter intervals. A latch more than one frame counter increment
after submission is recorded as late. These are driver observations rather
than panel or application-to-photon measurements.

On the N100, a kill from the 1280×800 USB shell restored the 1920×1080 firmware
timing and replacement driver. A separate warm boot with the pending-flip
fixture logged the kill at 6.293991 s, firmware restoration at 6.387967 s,
and the replacement latch at 6.604619 s. Linkr keyboard input still reached
the shell. Both virtio 2D/VirGL production and self-test boots passed with
VT-d and AMD-Vi.

### Native desktop and paired writeback measurement

The N100 booted the UUID-selected writable NVMe ext2 root with the Intel
scanout driver, TVVT, Waybar and the graphical login. USB keyboard input
opened the shell and launched the GTK Appearance window. The Realtek driver
acquired its address by DHCP. A 1 MiB HTTP transfer from the wired host
matched its source SHA-256.

A single-character terminal update alternated every 80 ms with Waybar and the
rest of the desktop running. The two samples below use increments between
128 completed flips per treatment, alternating on the same 1920×1080 output.
The arm interval includes writeback and verified displacement of the previous
surface.

To reproduce the comparison on the instrumented NVMe build, start the Waybar
desktop and record the current `intel-display: fixture:` counters from
`dmesg`. Repeatedly overwrite the same terminal cell with two alternating
characters, 80 ms apart. Measure the change between counter reports for each
treatment after the desktop has settled. Divide the byte and time deltas by
the corresponding flip-count delta. Keep the same mode throughout the sample.

| Per treatment | Full-image | Dirty span |
| --- | ---: | ---: |
| Mean bytes targeted by cache writeback per flip | 8,294,400 | 152,583 |
| Mean writeback interval per flip | 506.8 µs | 11.9 µs |
| Mean total arm interval per flip | 27.55 ms | 27.14 ms |
| Late latches in the 128-flip sample | 0 | 0 |
| Display kernel entries per submitted flip | 1 | 1 |
| Pixel copies per damaged pixel | 2 | 2 |

Each treatment uses eight copied bytes per pixel in the submitted damage
regions, including the maintenance copy into the displaced surface. For a
1920×1080 full repaint that is 16,588,800 bytes copied. Cache writeback covers
the back buffer's merged span across consecutive updates, so its byte count
differs from bytes copied. The extra frame counter advance for confirmed
retirement still dominates the arm interval.

In a separate ten-second idle desktop interval with both treatments enabled,
`intel-gpu-drv` used 0.38 ms of user CPU and 25.08 ms of kernel CPU, about
0.255% of one N100 core. TVVT and Waybar used about 1.7 ms each. This
measurement includes cursor and panel activity.

A warm reboot returned to Linux. Offline e2fsck passed and Linux verified the
transfer's checksum from the Tunix partition. The disposable fatal fixture
then selected 1600×1200 at 60 Hz. Linkr captured the 1600×1200 signal and read
`[panic] intel-display: fixture: fatal banner on native scanout` in the last
five lines. This exercised physical output without a serial link or a return
to the 1920×1080 firmware mode.

The first physical restart reached the writable NVMe root and accepted a
USB login. The on-disk driver records came from a different development
signing domain than the installed EFI image. Tunix refused those drivers and
left the firmware console available. Linux then installed the EFI image,
driver binaries, and signed records from one build and verified their hashes.
An S5 shutdown followed by an RTC wake showed the firmware POST and booted
that installation to graphical login. The USB keyboard opened TVVT with
Waybar at 1920×1080. The NVMe root retained the previous transfer's checksum,
and the Realtek interface obtained its DHCP lease and transferred the same
1 MiB file again. The boot log confirmed admission of both disk drivers and
the Intel plane latch at the active timing.

A ten-second idle sample on the production dirty-span path used 1.22 ms of
user CPU and 21.64 ms of kernel CPU in `intel-gpu-drv`, or 0.229% of one core.
The earlier 0.255% sample alternates full and dirty-span writeback and serves
as context for this sample.
