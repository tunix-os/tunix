# Display portability checks {#display_portability_audit}

A virtio upload can finish reading a source while its copy stays visible.
An engine scanning the source directly can keep reading it for many refreshes.
Use the [display contract](display-contract.md) to decide when an application
can reuse storage. Exercise both lifetimes before changing the shared API.

## Implementation and qualification

| Path | Implementation | Qualification |
| --- | --- | --- |
| Acquisition and launch | Boot publishes retained PCI records. The resource owner checks register windows against the acquired extent. NIC providers own MAC and queue geometry. Device policy selects the driver image and SDK contract. VT-d preservation tracks every reserved range for each requester. The Alder Lake-N graphics adapter owns its contiguous-range requirement and GGTT observation. Driver restart checks the previous incarnation. | Two GPU instances boot from the signed disk driver with its recovery executable and catalog entry omitted. The independent SDK driver exercises the wire in a native guest. |
| Output negotiation | The terminal, greeter and graphical clients can skip disconnected connectors. New drivers can advertise pixel offset, format, byte pitch, revisioned metadata and checked enrollment. Display-srv receives the authorized candidates in bootstrap-preference order when the driver supports policy selection. Older drivers retain the single-scope handoff. | The terminal guest test selects a distinct timing with identical dimensions, checks the active timing, rejects the stale request and restores the original. The SDK fixture exercises disconnect/reconnect during enumeration. |
| Buffer ownership | Libc separates software submission and reclaim. Native wlroots submits from the scene thread and waits for release on its presenter. Virtio releases after its final source read. Immutable EGL scanout holds the allocation leaf through displacement. An independent display-only SDK fixture exercises padded rows, equal-size timings, hotplug during enumeration, and stale enrollment on both Linux and Tunix sockets. | Production wlroots and terminal-srv support demand-allocated source pools. AMD-Vi and VT-d Pixman/Waybar guests exercised delayed release through VT switches and compositor death. Qualify independent hardware scanout separately. |
| Render routing | Output metadata identifies the accepted render incarnation and immutable import layouts. Native EGL setup and compositor feedback use that incarnation. The software path can use a display-only provider. | Two independently accelerated providers passed exact endpoint lookup, selected-driver replacement and terminal failover in both PCI orders under VT-d. |

### Which multi-device cases run today?

`test-display-multiple-uefi QEMU_VIRGL=1` places one accelerated and one
display-only GPU on separate PCIe root ports. It runs twice, reversing their
PCI port addresses. An unprivileged process connects by exact render-provider
incarnation, opens a context on the accelerated device and receives `ENODEV`
on the display-only device. Init then replaces the selected driver and the
terminal repaints. A second driver exit transfers the VT to the surviving
GPU. Terminal-srv prepares grids for all physical VTs, paints the retained
cells at the new geometry and publishes the resize to applications. This
qualification caught a refusal to recover on a smaller screen. Both topologies
passed with VT-d and AMD-Vi. These are two
instances of the virtio backend. QEMU's `virtio_gpu_gl_device_realize` permits
only one in-process VirGL device per VM. The bundled out-of-process
`vhost-user-gpu` advertises EDID and optionally VirGL. Its libvhost-user
transport does not offer `VIRTIO_F_ACCESS_PLATFORM`, which Tunix requires for
the protected DMA path. The mixed-device run therefore proves render selection
and refusal on a display-only peer.

The dual-accelerator variant runs a second VirGL instance out of process
and exposes it as a separate PCI function through VFIO-user. With VT-d, both
PCI orders passed exact context lookup on both devices, selected-driver restart
and failover. An unprivileged client kept both contexts open and received
`ESTALE` when importing a live texture from the other GPU. Host VFIO-user requires MSI-X eventfd delivery and range-granular
DMA unmapping for this topology. The fixes live in an isolated test library.
See the [fixture build and invocation](../tests/display/README.md).

The native SDK test compiles and endorses `pitched-display-drv` from installed
headers on the AHCI disk root. It runs a separate client against that driver.
The host and guest fixtures check a nonzero pixel offset, untouched padding,
equal-size modes, disconnect and reconnect during enumeration, and a pending
read after peer exit. This exercises the wire and the SDK.

A separate protected virtio qualification profile feeds the real guest output
through terminal-srv and wlroots. Set `DISPLAY_TEST_RETAIN_FRONT=1` on
`test-tvvt-native` to expose pool-only scanout, a nonzero pixel offset and
padded rows, and to retain the displayed source until a replacement or disable
completes. The underlying QEMU device still uses uploads.

The two-GPU graphical login fixture (`test-wayland-login DISPLAY_TEST_SECOND_GPU=1`)
passed on VT-d, including display policy death while active and suspended.
With `DISPLAY_DISK_ONLY_TEST=1`, the kernel contained no embedded
virtio GPU ELF. It authenticated the disk driver for both devices, completed
graphical login, and restored text after display policy restart.
The AMD-Vi native Pixman/Waybar fixture passed with split submission and
reclaim, including VT switching and recovery after compositor death. Both
use virtio uploads. The SDK direct-scanout fixture separately checks that
only a confirmed replacement retires the former front and that disconnect
alone does not release the new one.

## Reviewing a new display backend {#display_portability_gates}

| Gate | Evidence |
| --- | --- |
| Discovery and authority | Host PCI and IOMMU replays cover changed resource order, missing proof, non-virtio MSI-X and ambiguous firmware ownership. A refused device leaves the firmware console usable. Verify the existing AMD-Vi and VT-d guest handoffs and sibling NIC startup. |
| Wire and pixels | Drive the second provider through production libc, terminal-srv and wlroots. Check visible pixels and padding, independent modes with equal dimensions, enumeration races, late releases, stale replies and service restart. A model-only unit test cannot close this gate. |
| Login and applications | Run `test-virtio-gpu-production`, `test-virtio-gpu-guest`, `test-mesa-egl`, `test-wayland-login`, `test-wayland-greeter` and `test-tvvt-native` sequentially on both virtual IOMMUs as applicable. Include Pixman, VirGL, VT switching and boot with graphics acceleration absent. |
| Frame cost and latency | Compare like-for-like W9 runs at the same mode, workload, renderer and vCPU placement. Record copied bytes per frame, kernel entries, idle and busy CPU, frame misses, and input-to-action separately from input-to-visible latency. Investigate regressions against repeat-run variation. Physical scanout and input-to-light remain hardware measurements. |

Keep wire-defined constants in the adapter that speaks that wire. For
example, virtio's `GET_DISPLAY_INFO` has 16 scanout entries per device.
That gives no bound on system-wide connectors. The demo's single 1080p
virtual output is a launch preference. Device IDs, documented register
definitions, the legacy packed-pixel format and explicit resource budgets
each retain their own scope. A new physical machine implementing a supported
contract should require only discovery and qualification.
