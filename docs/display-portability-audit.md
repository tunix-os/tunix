# Display portability audit and cleanup {#display_portability_audit}

The production display stack works with QEMU's virtio-vga device. Adding a
second GPU originally required edits from IOMMU admission through libc and the
desktop. The most important correctness gap was buffer reuse. A virtio upload
can finish reading a source while its copy stays visible. A display engine
scanning that source directly can continue reading it for many refreshes.

The implementation and qualification results below describe the current tree.
The later audit and stage tables record what prompted the changes. Native
Intel driver development is a separate project. Simultaneous multi-monitor desktop composition and Intel 3D are
separate projects. Choosing one output must already work on a multi-GPU machine.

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

### Interactive regression measurement

The native EGL/Waybar W9 run on the 9950X placed both guest vCPUs on host
CPUs 1 and 2 and renderer helpers on the other LLC. Each cell below is median /
p95 in milliseconds from injected input to an observed RFB pixel. The earlier
untraced run used 240 samples per case. The cleanup run used 300. This endpoint
includes the host display poll. Differences within a millisecond need repeated
runs before attribution to the guest.

| Workload | Earlier GUI | Cleanup GUI | Earlier terminal | Cleanup terminal |
| --- | ---: | ---: | ---: | ---: |
| Idle | 17.46 / 30.99 | 17.67 / 30.64 | 17.07 / 30.09 | 17.67 / 30.64 |
| CPU | 19.41 / 33.60 | 19.36 / 33.01 | 20.82 / 34.87 | 19.53 / 33.61 |
| I/O | 17.45 / 31.01 | 17.56 / 30.60 | 17.42 / 30.43 | 17.76 / 31.19 |
| GPU | 17.61 / 31.33 | 18.12 / 31.58 | 17.46 / 30.85 | 17.77 / 31.00 |

A separate paced-key run measured PS/2 IRQ handler entry to the client’s
Wayland keyboard callback, excluding drawing. Across 300 key presses per
workload the idle median/p95 were 45/48 µs and the CPU-load median/p95
were 61/126 µs. Neither run had a key press over 1 ms.

The 1080p terminal scroll probe submitted 24 frames for 128 lines, with
9,437,696 bytes of damage and 15.49 ms of terminal CPU time in one run. Damage
bytes measure the upload regions. The guest cannot determine physical refresh
misses from a virtio command fence. Neither W9 nor this probe counts all guest
kernel entries per frame.

## Where hardware assumptions cross ownership boundaries

| Area | Behavior at audit time | Consequence |
| --- | --- | --- |
| PCI acquisition and IOMMU enrollment | `kernel/iommu/platform.cpp` filters by Ethernet/VGA class and requires either the retained Realtek NIC handoff or `pci::fixture_acquisition`. `kernel/device/runtime.cpp` checks those paths again. `kernel/pci/laboratory.cpp::acquire_gpu` expects the GOP framebuffer at the start of BAR0, registers in BAR2 and MSI-X in BAR4. | A matching driver and a valid protected requester with another layout cannot enroll. The Q35-specific proof belongs with its acquisition backend. |
| Inherited graphics | `kernel/firmware/pci_inventory.hpp` uses a fixed Intel BAR-size table. `kernel/drivers/display/intel_gop.cpp` looks for a particular GPU and host bridge. The graphics preservation path in `kernel/iommu/dmar_handoff.cpp` accepts one reserved range and carries one graphics record. | Preserve the qualified firmware display while generalizing the ledger to carry the actual resources and obligations of each requester. A new board must never inherit guessed extents or discard an unexplained reservation. |
| Kernel device operations | `kernel/include/kernel/device_provider.hpp` combines NIC pair geometry and virtio display queue fields. `kernel/device/runtime.cpp` counts GPUs by virtio policy identity, requires one writable register region, and uses a virtio capability parse for MSI-X. Its display mapping, DMA permissions, render admission and CPU detach paths also branch on virtio. | Adding an ID to a GPU list would leave preparation, revocation and accounting wrong. Follow each resource from acquisition to final release. |
| Driver launch and SDK | `kernel/security/service_policy.cpp` gives the GPU role a virtio path and budget. Embedded and disk launch check the single GPU contract. `tools/driver_sdk.py` fingerprints virtqueues and VirGL via the common GPU headers. Meanwhile `userspace/libc/display_client.cpp` imports the presentation slot and event layout from the services tree. | A virtqueue change can invalidate an unrelated driver while a change to the actual client/driver wire can escape the SDK fingerprint. Disk endorsement and the existing exact image and PCI matches are useful foundations. |
| Inventory and modes | `include/tunix/display_inventory.h` publishes an array of enabled flags, dimensions and EDID byte counts. An open selects an array index, and a modeset requests dimensions. The active terminal reports `flexible = 1` in `userspace/services/terminal/main.cpp`. | Clients cannot distinguish two timings of the same size, identify a connector across a snapshot change, or tell arbitrary virtual resize from a sink's advertised modes. |
| Surface layout | The display offer has a byte extent and command offset. Libc publishes `width * 4` as the stride. `userspace/services/terminal/gpu_console.hpp` uses pixel width for row addressing and clearing. | A padded provider surface would draw successive rows at the wrong address. An application's own tightly packed SHM allocation remains valid. |
| Presentation and retirement | The libc software API gives the caller writable pixels again when present returns. The native wlroots allocator accepts one composition target. Its presenter records job retirement as the presentation timestamp. See `userspace/programs/desktop/native.c` and `userspace/services/display/virtio/session.hpp`. | A direct flip needs separate acceptance, displaced-buffer release and optional measured presentation events. A successful commit alone cannot make the new front writable. |
| Selection and recovery | `userspace/init/main.cpp` enumerates drivers but stops the loop at the first failed launch, then selects and recovers slot zero. The terminal chooses the first usable connector. The greeter and native desktop open connector zero. | The text console, greeter and session can select different outputs. A disconnected first port or a failed unrelated GPU can prevent use of the seat's working output. |
| Wayland and EGL | The native desktop supplies 60,000 mHz and the name `TUNIX-1`. The reference compositor labels the sink “Virtual output.” Mesa's Tunix winsys connects to the unqualified `render` endpoint. `kernel/ipc/services.cpp::render_scope_for` resolves that name to the lowest live incarnation, although exact lookup already exists. | Display and render providers can differ. An EGL client can open an incompatible renderer and only learn of the mismatch when its buffer is imported. Synthetic output facts are appropriate on explicitly virtual outputs. |

The [G1 owner contract](display-contract.md) already specifies generations,
pitch validation, late completion and safe reuse. Its host tests are a
starting point. The missing coverage is the **production wire and its
consumers** when the next backend makes different promises.

### Three dependencies a kernel-only change would miss

- **The virtio driver discards discovery results.** The PCI parser decodes the
  capability regions and notify multiplier. After checking the expected QEMU
  layout, `kernel/device/virtio_gpu.cpp::transport` reconstructs the notify
  length and multiplier from literals. Retain the validated regions for the
  life of the grant and use them for reset, submit, IRQ acknowledgement and
  restart. Before delegating an MMIO page, check every register sharing it.
  A layout that mixes a doorbell with privileged registers may require a
  checked kick. Ordinary drawing and safe queue writes stay in userspace.
- **Driver selection starts before the installed package is consulted.**
  `kernel/proc/userspace.cpp` requires embedded backing before trying the
  endorsed disk image. Its NIC path indexes executable names by policy IDs
  2–4. `kernel/security/service_image.cpp` selects the first embedded GPU
  image for the role. Resolve a device to one reviewed policy, then select
  an endorsed image for that policy from disk or embedded recovery. Test an
  installed second driver with no embedded copy.
- **Diagnostics share the singleton assumption.** The final graphics-table
  correlation in `kernel/iommu/dmar_survey.cpp` requires exactly one GPU,
  one host bridge and one reservation. Report evidence per requester even
  when takeover is declined. A diagnostic should identify the missing
  relationship on the second device.

## Cleanup sequence

| Stage | Changes | Completion test |
| --- | --- | --- |
| DP0 — Establish the counterexample | Capture current virtio pixels, restart behavior and performance. Add a qualification-only display provider using the production client wire, plus independent PCI/handoff replay inputs. Give it padded rows, selectable delayed release and sparse connector IDs. | Exercise the existing one-output case. Record which second-provider cases fail before changing the contracts. Keep fixture access out of production grants. |
| DP1 — Separate discovery from device authority | Publish retained resources keyed by PCI segment, requester and catalog epoch. Carry assigned extents, ownership group, scoped reservations and firmware use. Let reviewed providers declare class, register access, DMA protections, IRQ and retirement operations. Use PCI capability discovery for MSI-X. Keep queue layouts and capsets in the backend. | Replay moved BARs, a GOP offset, multiple requesters/ranges, and devices with zero, read-only or multiple delegated MMIO pages. Check group isolation and rejection of overlapping, stale or unproven resources. Regression-test NICs sharing this code. |
| DP2 — Match the driver and version the wire | Select an endorsed driver for the discovered device and reviewed policy. Split common display, optional render and backend-specific SDK contracts. Publish presentation and event wire records in the SDK. Preserve image, device, ABI and resource checks on launch and restart. | Build an SDK-only second driver. A virtqueue-only change must leave the common fingerprint stable. Changing a shared wire record must change it. The same driver offered for a mismatched device or ABI must be rejected. |
| DP3 — Discover outputs and modes | Return a revisioned inventory with provider-scoped output identities, connector status, timing IDs, current and preferred modes, pixel layouts and supported operations. Carry explicit unknowns for absent EDID, physical size, refresh or vblank. Publish a new revision on change and reject stale operations. | Advertise equal-sized modes at different refresh rates, change inventory during enumeration, and unplug/reconnect at the same slot. Query and set a supported timing through the terminal's real control path. |
| DP4 — Negotiate buffers and prove release | Advertise byte pitch, format, offset and accessible extent. Validate them at mapping and import. Implement acquire, present and release on the shared lane with demand-funded per-output buffers and backpressure. A copying driver releases after its last source read. A direct driver releases the displaced front after confirmed retirement. | Delay retirement across several flips, check untouched row padding and verify partial damage as buffers alternate. Exercise cancellation, VT switch and driver death with a frame pending. Uncertain hardware ownership must retain backing. |
| DP5 — Select the seat once | Bootstrap from the verified firmware output where possible. Give display-srv the authorized candidates and let it select a connected output. Carry that provider, connector and generation through terminal-srv, greeter, VT transitions, desktop and recovery. Report observed output metadata to Wayland. | Reverse device order, disable connector zero and fail the first driver launch. Text and graphical sessions must agree on the working output. Replacement requires fresh grants. Keep display-srv out of each frame. |
| DP6 — Select render and qualify performance | Supply render-provider and import-format feedback to native EGL/Wayland clients for the selected output. Use exact-incarnation lookup. Negotiate acceleration separately from scanout and allow a display-only provider to run Pixman/SHM. Measure the existing per-frame descriptor transfer before optimizing it. | Exercise two render providers, a display-only provider and provider loss. A buffer from an incompatible provider must receive a clear refusal or an explicitly selected compatible path. Run the regressions and measurements below. |

Keep the current GPU revision 7 available only for its exact virtio contract
during migration. Introduce negotiated records alongside the existing software
and accelerated session versions. A legacy writable-source client can use a
backend that copies before returning release. If that promise cannot be met,
refuse the incompatible session before mapping pixels. Turn on a new path only
after its provider and consumer both implement it.

## Acceptance before Intel work resumes {#display_portability_gates}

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
