# Native display bring-up

The first client is the physical text console. Target Q35/OVMF with the 2D
virtio-vga device, then the Intel UHD display on the N100. Keep demo, survey
and recovery boots usable during bring-up.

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

Display-srv owns output policy and grants scoped presentation leases.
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

G3 will pin the upstream Fira Code release and ship its SIL Open Font License
and attribution. Use ordinary monospaced glyphs for the cell grid; programming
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
