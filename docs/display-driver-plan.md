# Native display bring-up

The first client is the physical text console. Target Q35/OVMF with the 2D
virtio-vga device. After G3, follow the @subpage graphics_render_plan "VirGL, EGL and Wayland implementation plan" on QEMU. G4/G5 remain the later Intel UHD display work on the N100. Keep demo, survey and recovery boots usable during bring-up.

| Stage | Deliverable | Gate |
|---|---|---|
| G0 | Record the firmware-owned console on one virtual GPU. Exercise an interactive high-resolution GOP boot and the independent diagnostic fatal path. | Verify the PCI display inventory, accepted geometry and actual screen pixels. Inject an NMI with serial disabled. |
| G1 | Define native output discovery, mode test/commit, primary scanout buffers, damage, completion and lease revocation. | Reject stale generations, out-of-range damage and unauthorized commits. Exercise allocation failure, disconnects and in-flight retirement. |
| G2 | Implement virtio-gpu-drv with protected DMA, discovered virtqueues, display info and optional EDID. Create and attach linear resources, transfer dirty regions, select scanout, flush and retire. | Pixel-check corners, stride and channel order, partial damage, resize, lost completions and driver restart. |
| G3 | Add CPU rasterization in terminal-srv with Fira Code, grayscale antialiasing, configurable size, glyph cache and damage batching. Preserve existing cell widths, UTF-8 coverage, cursor shapes, PTYs and line discipline. | Test interactive shell, Vim, htop, VT switch, SIGWINCH, independent PTY sizes and driver restart. Measure scroll CPU, transferred bytes, notification rate and input-to-visible latency before enabling demo by default. |
| G4 | Survey the N100 under Linux with Linkr attached. Compare EDID, VBT, active pipe/plane, framebuffer layout, power and clocks with a read-only Tunix probe. Adopt the existing mode and flip to a Tunix surface. | Verify isolation, reserved backing, GGTT translation, active surface readback and visible pixels before changing timings. |
| G5 | Implement the discovered Intel output path using the appropriate upstream display-generation sequence for power, clock, watermarks, transcoder, encoder and link training. | Exercise cold and warm boot, a real timing change, rejected modes, sink loss/return and clean recovery. Recheck USB, NVMe and networking. Prefer 1080p when advertised. |

## Ownership and lifetime

The kernel owns early and fatal output, device admission, IRQ and DMA leases,
and retirement. Each admitted GPU gets a driver process. Keep unsafe mixed
register pages and Intel GGTT updates behind checked device-provider operations.
Discover assignments and connectors at runtime. The firmware graphics
reservation established on the N100 is evidence for preserving scanout, not a
general-purpose DMA grant.

The display policy is responsible for granting scoped presentation leases. The single-console implementation uses signed init for this bootstrap decision. A separate display-srv is intended for multi-client policy.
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
