# Display portability checks {#display_portability_audit}

A virtio upload can finish reading a source while its copy stays visible.
An engine scanning the source directly can keep reading it for many refreshes.
Use the [display contract](display-contract.md) to decide when an application
can reuse storage. Exercise both lifetimes before changing the shared API.

## What each fixture demonstrates

A second instance of a driver exercises routing. A different implementation
exercises the shared interface. Use both kinds of tests.

| Fixture | Boundary exercised |
| --- | --- |
| `test-display-portability` | Display discovery, checked output enrollment and buffer lifetime. Include equal dimensions with different timings and a previously valid timing becoming stale. |
| `test-render-portability` | Disjoint provider, memory and protocol capabilities, connection selection, exact restart identity and image layouts. |
| `test-render-provider` | A [render-only driver](render-contract.md) exchanges sealed, pitched color images with Mesa softpipe. Exercises independent request, import and export code with VirGL compiled out of Mesa. |
| `pitched-display-drv` in the native SDK test | An independent display-only driver built from the installed SDK. Verify pixel offsets, untouched row padding, equal-size modes, disconnect during enumeration and a pending read after peer exit. |
| `test-tvvt-native DISPLAY_TEST_RETAIN_FRONT=1` | Padded, pool-only scanout. Retain a source until confirmed replacement or disable while terminal-srv and wlroots use the ordinary wire. The underlying device still uploads pixels. |
| `test-wayland-login DISPLAY_TEST_SECOND_GPU=1` | Display policy recovery during active and suspended graphical sessions. Add `DISPLAY_DISK_ONLY_TEST=1` to require the signed disk driver. |

## Multiple devices

Run `make -j32 test-display-multiple-uefi QEMU_VIRGL=1` under both virtual
IOMMUs. It reverses PCI addresses for one accelerated and one display-only
virtio device. Check exact render selection, refusal on the display-only
peer, replacement and terminal failover. The VT should repaint the retained
cells even if the surviving monitor is smaller.

QEMU permits only one in-process VirGL device. The bundled vhost-user
transport lacks the protected DMA feature required by Tunix. The optional
[dual-accelerator fixture](../tests/display/README.md) uses a separate
VFIO-user process with MSI-X eventfd delivery and range-granular DMA
unmapping. Verify the two devices can hold contexts concurrently and
reject each other's allocations with `ESTALE`.

## Hardware ownership

A device backend validates hardware resources against retained PCI records.
The boot display registry calls the port's availability and grant operations
for the exact device and incarnation. Only a provider that has established
its own firmware handoff can publish a candidate. For example, the
[Intel display adapter](intel-display-reference.md) owns the contiguous
reserved-range requirement and live graphics translations.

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
