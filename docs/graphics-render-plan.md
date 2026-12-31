# Rendering, EGL and Wayland {#graphics_render_plan}

Test the layers independently. An offscreen Mesa draw checks render
submission. A Wayland shared-memory client checks the compositor without
client GPU rendering. An EGL window exercises both paths together.
See [TVVT](tvvt.md) for normal desktop startup.

## Ownership

The kernel retains PCI, DMA isolation, IRQs, descriptor rights and device retirement. One userspace GPU driver per device owns queues, contexts, resources and fences. Mesa compiles shaders and batches commands in the application. Render authority alone permits neither modesetting nor reading other clients' buffers. The [display contract](display-contract.md) continues to govern output leases.

Init delegates the output for the rendering and software-window fixtures. In production, display-srv coordinates seat and output handoff between the console and the foreground graphical session. Drivers and input-srv enforce the grants locally. User-srv establishes session identity. Terminal-srv owns text VTs, PTYs and canonical cells. The compositor runs as a session process and owns window state, focus and composition.

The application submits work through Mesa and commits a buffer reference
over Wayland. The compositor presents under the target monitor's lease.
It can submit an eligible fullscreen buffer directly or render a composed
image. Init, user-srv and display-srv stay out of the per-frame path.

## Crash and handoff qualification

| Failed component | Required behavior |
| --- | --- |
| Client or its Mesa | Close admission and remove its windows. Retain accepted work and imported buffers through retirement without requiring an acknowledgement from the dead process. Another client keeps animating and accepting input. |
| Invalid or hung GPU workload | Reject unauthorized references. Budget work per client and monitor progress. Attempt context recovery only with proven isolation; escalate an engine-wide stall to device recovery. |
| Compositor | Revoke input and presentation. For an unlocked login, restore a text VT or start a fresh session. Clients must reconnect to reconstruct windows. |
| Display policy service | Healthy grants keep working. Pause new grants, then reconcile provider-owned session, incarnation and lease generation after restart. Kill the service at each step of a VT switch. Verify pixels and the actual keystroke recipient. |
| Input or terminal service | Fresh input enrollment clears held keys, repeat, buttons and grabs. A terminal process crash can lose its cells and hang up PTYs; an independently leased graphical session should survive. |
| GPU driver | Wake clients with device loss, retain uncertain backing and establish quiescence before reuse. Re-enroll under a fresh incarnation; restore console pixels from surviving terminal state. Inject death during upload, rendering, readback and scanout. |
| Device, host renderer or kernel | Inject a stalled completion separately from process death. Verify reset and retirement or quarantine the device. An in-process QEMU renderer failure can terminate the VM. Preserve firmware diagnostic boot where fatal output would otherwise require stalled queues. |

For cross-user switches and logout, revoke old input delivery first and confirm a clear or replacement frame before enabling input for the next session. Offscreen rendering can continue independently of seat and presentation authority.

## Accelerated graphics with VirGL {#virgl-qualification}

The [render protocol](render-contract.md) supports multiple backend families.
These QEMU instructions exercise the [virtio GPU's VirGL path](virgl.md).

On a KVM development host, install the [normal build tools](../README.md)
plus the EGL, OpenGL, GBM, libdrm, X11 and libepoxy development packages.
Make sure the current user can access the host GPU's render node.

```sh
make -j32 qemu-build QEMU_BUILD_JOBS=32 QEMU_VIRGL=1
make -j32 demo QEMU_VIRGL=1
```

The QEMU build installs a private virglrenderer 1.3.0 under `build/tools`.
The patches in `tools/virgl/` cover shader image unbinding, multisample
indexing, sampler anisotropy, geometry shader outputs, fragment output
locations, layered blits and texture transfers. For scattered backing the
renderer can copy tightly packed rows in one pass even when the attachment
is larger than the image.

Rebuild QEMU after updating the patches. An existing emulator keeps its own
renderer. If guest `glxinfo -B` reports 1024 times the host's video memory,
check that QEMU uses the current renderer. It converts the host NVX query
from KiB to MiB before publishing the VirGL memory size.

Mesa and the renderer negotiate byte-accurate buffer texture ranges. Older
renderers use whole texels, so Mesa requests stricter alignment there. Set
`QEMU_VIRGL_RENDERER=system` at QEMU build time to compare with the host package.

| Configuration | Result |
| --- | --- |
| `QEMU_VIRGL=1` | The accelerated guest uses `virtio-vga-gl`. The default `QEMU_GPU_HOSTMEM=1G` reserves a PCI address window. Host-visible buffer memory is allocated on demand. |
| `QEMU_GPU_HOSTMEM=256M` | Select a smaller power-of-two window, specified in MiB (`M`) or GiB (`G`). Apply the same choice to comparison guests. |
| `QEMU_GPU_HOSTMEM=0` | Exercise hardware rendering without persistent coherent storage. A capable host can still offer GL 4.3 and GLES 3.2. |
| `QEMU_GPU_IOEVENTFD=0` | Compare ordinary emulated queue notifications with the default KVM eventfd path. Match this choice in both guests. |
| `QEMU_VIRGL=0` | Use the software desktop. Mesa softpipe supports surfaceless, Wayland and X11 clients. |

With a suitable host and a usable blob window, Mesa can expose **OpenGL 4.6
core, GLSL 4.60 and OpenGL ES 3.2**. Always query the actual context.
Neither a particular host GPU nor a window size guarantees these versions.
The [Mesa packages](ports.md) provide EGL on Wayland, X11 and surfaceless
displays. [Xwayland](xwayland.md) also supports direct GLX. These are native
Tunix paths with no dependency on guest DRM device nodes.

### Verification

Run guests sequentially. Select the virtual IOMMU with
`IOMMU_TEST_VENDOR=amd` or `intel`.

| Command | Checks |
| --- | --- |
| `make -j32 test-render-provider` | Independent CPU render service, pitched ABGR images, producer exit, real Mesa clients and Wayland swaps without a VirGL device. |
| `make -j32 test-mesa-egl` | VirGL renderer, visible EGL scanout, export across client death, transfer layout, multithreaded contexts and features appropriate to each reported version. GL 4.6 exercises SPIR-V specialization, direct state access and both desktop GL libraries. |
| `make -j32 test-mesa-egl MESA_TEST_VIRGL=0` | Surfaceless software contexts and verified pixel readback. |
| `make -j32 test-virtio-gpu-guest QEMU_VIRGL=1` | Kill the driver with scanout, an open submission queue, a pixel lane and a coherent buffer. Check stale kicks, unread replies and mapped addresses after replacement. Repeat with `QEMU_GPU_HOSTMEM=0` for the transfer-only path. |
| `make -j32 test-virgl-pressure` | Fill the aperture, verify staged vertex uploads and check client death and reuse. Exercise connection loss, reset notification and a fresh EGL context. Restrict new guest mappings and read back maximum-width integer texture rows. |
| `make -j32 test-virgl-cts` | Builds pinned Khronos GL CTS sources with the Tunix cross toolchain. Runs selected GL and GLES groups in a disposable guest. Requires CMake and Ninja. |
| `make -j32 test-wayland-egl` | The window-system path, including resizing, compositor sampling, fullscreen and native display. |
| `make -j32 test-xwayland-desktop TVVT_NATIVE_RENDERER=egl` | X11 window presentation, including Glamor, GLX, EGL, direct flips and recovery. |
| `make -j32 test-firefox-webgl` | [Firefox WebRender and WebGL](firefox.md) in a real TVVT login. |

Set `VIRGL_CTS_GROUPS` to one of these files or supply a file with one
case pattern per line. Reuse source archives via `VIRGL_CTS_CACHE`.

| File under `tests/virgl-cts/` | Selection |
| --- | --- |
| `groups.txt` (default) | Targeted dEQP and Khronos GL and GLES regression tests |
| `transitions.txt` | Shadow samplers, depth and stencil copies and FP64 varyings |
| `gl46.txt` | OpenGL 4.6 core main list |
| `gles.txt` | Khronos GLES 2.0, 3.0, 3.1 and 3.2 main lists and the 3.2 extensions list |

These runs do not constitute certification. The guest checks passes,
failures, waivers and incomplete executions. Inspect warnings and
unsupported counts in `build/mesa-test/test-virgl-cts-results/*.serial`.
The GL and GLES profiles use the main lists from the pinned CTS source. The report
groups unsupported cases by feature and reason. Other test programs,
including GTF, have separate lists.

### Isolate host driver failures

Reproduce a failing case on the host and in a Linux guest before changing
the Tunix transport. The optional RadeonSI build below uses the same Mesa
version and varying optimization fix as the guest, plus a targeted GFX11
cache invalidation. It needs the host LLVM development files and Mesa build
prerequisites. The environment applies to the command shown and leaves the
system driver and normal desktop unchanged.

| GL 4.6 case | What to check |
| --- | --- |
| `texture.shadow`, `texture_repeat_mode` | On affected GFX11 hosts, a depth clear followed by an upload can leave stale Z16 texels at any mip level. The VirGL driver initializes the entire mipmapped Z16 chain with zero uploads. |
| `texture_cube_map_array.sampling` | A shader can see stale stencil values after a framebuffer write to a mipmapped array. Check the host driver’s depth/stencil cache transitions. |
| `gpu_shader_fp64.fp64.varyings` | When Mesa merges identical outputs, a transform-feedback-only store that gains a shader consumer must export its value again. |

```sh
prefix=$(python3 -B tools/virgl/linux_mesa.py radeonsi -j32)
LD_LIBRARY_PATH="$prefix/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
__EGL_VENDOR_LIBRARY_FILENAMES="$prefix/share/glvnd/egl_vendor.d/50_mesa.json" \
make -j32 test-virgl-cts VIRGL_CTS_GROUPS=tests/virgl-cts/transitions.txt
```

For a **GTK window on a Wayland host**, include the Wayland EGL platform.
This needs host Wayland development files including `wayland-egl-backend`
and a scanner. The helper installs the pinned protocol XML into the private
prefix. Select the host driver only on machines using RadeonSI.

```sh
prefix=$(python3 -B tools/virgl/linux_mesa.py radeonsi --wayland -j32)
GDK_BACKEND=wayland LD_LIBRARY_PATH="$prefix/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
__EGL_VENDOR_LIBRARY_FILENAMES="$prefix/share/glvnd/egl_vendor.d/50_mesa.json" \
make -j32 demo QEMU_VIRGL=1 FIREFOX=1 DEMO_LOGIN_POLICY=graphical
```

### Compare offscreen throughput

`benchmark-virgl-linux` builds a temporary Linux initramfs using a readable
kernel with serial and virtio PCI support. Supply its installed module version
or a directory containing matching `virtio_dma_buf.ko` and `virtio-gpu.ko`.
Install static BusyBox, cpio, kmod, zstd and the host GBM, GL and EGL headers.
It uses host Mesa by default. For a matched comparison, build a Linux guest
prefix using the same release and VirGL fixes as the Tunix port. This keeps
Linux's DRM interface and its ordinary Mesa window-system driver.

```sh
prefix=$(make -sj32 virgl-linux-mesa)
make -j32 benchmark-virgl-linux IOMMU_TEST_VENDOR=amd VIRGL_MESA_PREFIX="$prefix" \
  VIRGL_LINUX_KERNEL=/path/to/vmlinuz VIRGL_LINUX_MODULES=/path/to/modules
make -j32 benchmark-virgl IOMMU_TEST_VENDOR=amd \
  VIRGL_REFERENCE=build/virgl-linux/amd.log
```

The matched build passes the Tunix userspace CPU flags to Linux Mesa.
Both benchmark clients use the same optimization level and LTO. Use the
same KVM host, QEMU, host renderer, guest memory, CPU topology and worker
placement. Set `SERVICE_BENCH_VCPU_CPUS` for the host. Both fixtures
prefer a separate last-level cache domain for QEMU and renderer workers.
`SERVICE_BENCH_HELPER_CPUS` supplies the fallback when no separate domain is
available. Check the recorded affinity at both ends of each run alongside
the renderer identity and raw timings. Keep other builds and guests idle.

| Metric | Timed interval |
| --- | --- |
| `finish` | Small draw with a GPU completion round trip per draw |
| `flush` | Small draw flushed per draw, with a final drain |
| `draw`, `fill` | Batched small or full-texture draws through final GPU completion |
| `upload`, `readback` | 1024 × 1024 RGBA8 transfers through final completion, reported as time and MiB/s |
| `mixed` | Upload a texture, draw it and read back the result each frame. Check the changed pixel before starting the next frame. |

Each workload runs a warm-up, then eleven timed batches. Full-image
comparisons are outside the measured interval. App CPU time excludes the separate Tunix driver
and host renderer. These measurements exclude presentation. Use the
[desktop latency tests](#wayland-w9) for input, frame pacing and contention.

Upstream references include [QEMU virtio-gpu](https://www.qemu.org/docs/master/system/devices/virtio/virtio-gpu.html),
[Mesa EGL](https://docs.mesa3d.org/egl.html), [VirGL](https://docs.mesa3d.org/drivers/virgl.html)
and [Khronos CTS](https://github.com/KhronosGroup/VK-GL-CTS).

## Base compositor and software windows {#wayland-software-window-implementation}

The ports pin Wayland 1.26.0, wayland-protocols 1.50, Pixman 0.46.4 and
Weston's 14.0.2 software test client. A matching host scanner generates the
core bindings. The Tunix scanner ships in `libwayland-bin`. This section
describes the smaller `twc` compositor. See [TVVT](tvvt.md) for the full desktop.

| Layer | Tunix implementation |
| --- | --- |
| Connection | Libwayland creates pathname listeners in the session user's mode 0700 directory and offers [direct streams](unix-direct.md). Clients use ordinary Wayland framing. The kernel handles descriptor transfer and connections that cannot enroll. |
| Event loop | Upstream epoll scheduling and timer heap. A lazy monotonic helper wakes its loop's pollable FD at the current heap deadline. A POSIX signal watcher parks in sigwait and forwards the notification through a socket. Out-of-loop poll wakes may need revalidation. |
| Software buffers | ARGB8888 and XRGB8888. The compositor uses checked copies from untrusted SHM into an owned image, then releases the client buffer. The standard libwayland access API exposes a temporary checked snapshot. Native compositors can use the checked copy directly and handle an invalidated backing store before composition. |
| Compositor | One migratable process with a Pixman scene, one output and xdg-shell v1 toplevels. Windows and regions allocate on demand. Damage limits the buffer copy and repaint. The same scene can use the accelerated backend. |
| Output | The headless backend owns CPU pixels. The native backend writes to the driver's scoped pixel mapping and submits damage through its shared event lane. Init participates in enrollment and VT restoration. Fenced completion releases pixels for reuse. |
| Weston evaluation | Weston 14 ran its simple-shm client with the headless Pixman backend on Linux. Its build requires libdrm, libinput and libevdev even in that profile. The Tunix compositor uses native output authorization and accepts the same upstream client's software buffers. |

The compositor advertises `wl_compositor` v1, `wl_output` v4, `wl_shm` v2
and xdg-shell v1. It supports software toplevels and ungrabbed popups. Native
presentation waits for one fenced submission before reusing the software surface.

For a headless session, create a private runtime directory and use the same
environment for the server and client. Install `tunix-compositor` and
`weston-simple-shm` from the ports workflow first.

```sh
export XDG_RUNTIME_DIR="$(mktemp -d /tmp/tunix-wayland.XXXXXX)"
export WAYLAND_DISPLAY=wayland-0
twc --socket "$WAYLAND_DISPLAY" &
weston-simple-shm
```

`make -j32 test-wayland-wire` checks direct enrollment, descriptor order on both paths,
outer event readiness and graceful disconnect. `test-wayland-scene` checks
overlap, blending, a configure/resize cycle, truncated SHM recovery and the
Weston client. `test-wayland-output` places that workload on a 2D virtio GPU,
captures native scanout pixels, retires the lease and checks the restored VT.

## Interactive seat

One physical seat can switch between terminal-srv and an unprivileged Wayland
session. The signed display-srv supervises the switch. Init admits its GPU
scope. A directly launched compositor receives its own image-bound output
scope and a receive-only input endpoint. Ordinary clients receive standard
Wayland objects through the private runtime directory.

| Operation | Contract |
| --- | --- |
| Grant | Pause input before parking the text scanout. Prepare a fresh endpoint for the compositor and activate it after the first frame is accepted. The provider rejects old seat epochs at display-session admission. |
| Input | Input-srv batches decoded PS/2 and relative USB mouse records through a private Unix packet endpoint. The kernel binds each direction to the enrolled process image. Display-srv is outside the event path. |
| Focus | The compositor exposes `wl_seat` v5 and uses xkbcommon with the packaged XKB data. Click-to-focus raises the surface family. Pointer motion uses an implicit grab while a button is held. Releases and modifiers follow focus and event serials. Clients repeat keys at the advertised 30 Hz after 400 ms. |
| Switch | Ctrl+Alt+F12 pauses delivery and restores text after the compositor acknowledges output retirement. The same chord restores the graphical session. The compositor retains its clients and scene, receives fresh endpoint descriptors, and repaints before resuming input. |
| Retirement | Both old endpoints are explicitly revoked. The incoming route discards queued input through the transition's report sequence while accounting for physical key and button state. Disconnect clears the Wayland devices' held state and focus. |

`test-wayland-seat` exercises real PS/2 keyboard and xHCI relative USB mouse
reports with separate virtual GPU and xHCI requesters. It switches away and
back while two windows remain connected, checks the text pixels during the
switch, and repeats the session under a different unprivileged UID. Repeat with both virtual IOMMUs.
The base compositor fixture and the [TVVT session](tvvt-session.md)
have different output and input policies.

### Starting and ending a local session

| Action | Result |
| --- | --- |
| `startwayland` | Opens the TVVT desktop with the selected panel. The default is [Quickshell](tvvt-shell.md). |
| `startwayland --terminal-only` | Starts the standalone fullscreen TVVT terminal. |
| `startwayland -- program args...` | Starts the named client after the first compositor frame. The client inherits the login environment, private runtime directory and display name. Session exit returns its status to the shell. |
| `startwayland --gpu -- program` | Selects accelerated composition on an output with a compatible render provider. |
| Ctrl+Alt+F12 | Switches between graphics and the retained text console. Switching back requires the original login to hold the foreground VT. |
| Ctrl+Alt+Backspace | Ends the visible graphical session and returns to text. Exiting the session client also returns to text. |

Plain `make demo` starts the boot VT at the graphical prompt and opens the
TVVT desktop after authenticating the demo account. Set
`DEMO_LOGIN_POLICY=graphical` for first-administrator setup or
`DEMO_LOGIN_POLICY=demo` for a text prompt. On an installed system, set
`mode=graphical` in root-owned `/etc/login.conf`. Other VTs offer text login.

| Graphical login phase | Owner and lifetime |
| --- | --- |
| Prompt | Init opens separate dialog and policy connections before starting the boot VT login worker. Display-srv recognizes init’s kernel-supplied peer identity and launches an unprivileged single-surface greeter. The greeter has no application socket or account-service handle. |
| Authentication | The login worker owns the prompt sequence and calls user-srv for first-account setup, password verification and session admission. The greeter draws prompts and returns typed answers on the dialog channel. Only display-srv can acknowledge retirement on the policy channel. Secret fields display no characters. |
| Transition | Display-srv waits for greeter exit, fences the output, restores the text route and acknowledges retirement. The login worker drops credentials to the authenticated account before launching a fresh graphical session. |
| Logout and recovery | Graphical logout restarts the boot-VT greeter. Ctrl+Alt+F12 at the greeter dismisses it for one text login. A boot without display policy can still use text login. |

The shell starts the compositor with the account’s groups, limits and mount
namespace. A one-use kernel invitation names its exact process and image.
Signed display-srv redeems it on the accepted control connection. The kernel
checks the live login leader, foreground process group and selected physical
VT. A new foreground job or a switch away and back invalidates an outstanding
invitation. Background jobs and remote PTYs cannot claim the seat.

An active [session lock](tvvt-session.md#lock-authority-and-recovery)
overrides ordinary VT and process recovery. The kernel retains the guard
across replacement of display-srv. The trusted greeter must authenticate
the original login before either text or graphical access resumes.

The control connection carries setup, switching and teardown. Input-srv sends
input directly to the compositor, and the compositor presents directly to
the GPU driver. The kernel withdraws stale scanout connections when returning
the output to terminal-srv. Text input resumes after the terminal repaints.

`make -j32 test-wayland-login` provisions a first-boot account on a disposable
ext2 disk. It launches a client as that user, rejects a background job and
a detached same-UID process with its own foreground PTY, and forces withdrawal by assigning the foreground
to another process group. A second login launches Weston’s SHM client as root.
The fixture checks QEMU scanout pixels on both VT switches, sends the logout
chord, and checks that the first user's shell still owns its terminal. These
checks exercise the VirtIO GPU on QEMU/KVM.

`make -j32 test-wayland-greeter` reads the graphical prompts from the scanout,
types first-account and login responses, checks a rejected password and verifies
the fresh greeter after graphical logout. It then exercises a text-VT login.
The fullscreen terminal and its PTY latency checks are described in the
[terminal guide](tvvtt.md) and [desktop tests](tvvt-validation.md).

## Accelerated EGL windows

Mesa implements `EGL_PLATFORM_WAYLAND_KHR` using `wl_egl_window`.
The compositor exposes `tunix_buffer_manager_v1` from
`tunix-wayland-protocols`. Version 2 sends the render incarnation and
accepted image layouts before the first client buffer. Version 3 adds
[persistent slots](render-contract.md#persistent-presentation-slots).
Mesa selects a matching backend and uses the intersection of their capabilities.

A provider mismatch or empty layout intersection precludes this exchange.
A software compositor can still accept ordinary Wayland SHM. See
[image exchange](render-contract.md) for layout and lifetime rules.

| Stage | Ownership and cost |
| --- | --- |
| Client swap | Mesa resolves the drawable and publishes a frame. Compatible providers can queue the render and snapshot together. Without slots, each frame transfers an immutable leaf. |
| Registration | Each slot needs one FD transfer and one `wl_buffer`. Mesa reuses released matching buffers, retires old sizes and trims excess idle registrations. Several buffers can await release. |
| Compositor import | TVVT validates geometry and provider at creation. A slot attachment acquires an immutable leaf only on first use. Superseded commits can skip this step. |
| Composition | GLES blends premultiplied color and treats X channels as opaque. Both sides negotiate the [image layout](render-contract.md#immutable-color-exchange). Damage limits repaint. Software buffers upload changed rectangles. Compatible GPU imports avoid a CPU pixel copy. |
| Output | A composed frame gets a separate output snapshot. An eligible fullscreen buffer can go directly to the output lease. The provider acquires the image before scanout. Device completion supplies no vblank timestamp. |

TVVT marks a validated XRGB or XBGR buffer opaque when it registers the
buffer with wlroots. The scene graph can then skip covered windows without
importing their pixels. This hint persists for the buffer's entire lifetime.
An alpha-bearing format alone never proves opacity.

Frame callbacks pace swap interval 1. Interval 0 allows a short overlap
with the server. If submissions outpace releases, Mesa synchronizes its
private Wayland queue. This proves protocol progress only. A compositor
can hold the current buffer until the next commit, and releases may arrive
out of order. Each release retires only its own attachment.

The Wayland server tracks clients with pending output. Each flush visits
those clients once and watches blocked sockets for writable credit. Sync
replies follow the ordinary event-loop flush, so configure events can
travel in the same batch. Clients must still handle them separately.

A toolkit can draw into an unmapped surface and skip its first swap.
On resize, Mesa invalidates the current GL framebuffer as well as the
drawable so the next draw uses the new dimensions even in that case.

`test-wayland-egl` checks compositor crash and replacement, then captures a
mixed 1920×1080 scene with independently colored client, overlap and exposed
regions. It rejects a software client buffer beyond the provider's texture
dimensions and verifies that other clients continue. It also runs Weston's
SHM and EGL examples together and renders microui through EGL. The host trace
checks GPU submissions and zero guest pixel readback.
Run it sequentially with virtual AMD-Vi and VT-d on a VirGL-enabled QEMU build.
The fixture qualifies one GPU and one output. See the
[portability checks](display-portability-audit.md) for other topologies.

### Recovery and restart

| Failure | Recovery |
| --- | --- |
| Compositor exits or is killed | Display policy retires the seat and waits for terminal-srv to reacquire and repaint before restoring text input. |
| Display policy dies with visible or suspended graphics | Kernel revocation closes the admitted control lane and invalidates old scanout grants. Init restores text and starts a fresh policy service. The next graphical session obtains fresh authority. |
| GPU provider exits | Init attempts one supervised provider replacement and updates the scope used for display policy and console recovery. |

The W6 login fixture kills the active compositor and kills display policy
during visible and suspended graphics. It checks scanout and verifies that a
new compositor can claim the seat after policy restart.

### wlroots port

Tunix packages wlroots 0.20.2 with the Pixman renderer, headless and nested
Wayland backends, shared-memory allocation and [Xwayland](xwayland.md).
The build uses Wayland 1.26. libdrm supplies the format
and ABI definitions used by wlroots. Tunix scanout and accelerated presentation
continue through the native compositor and GPU driver. The wlroots build
leaves DRM, libinput, GBM and the Linux desktop session backend disabled.

Clients can resize or truncate shared memory while a compositor reads it.
The Tunix wlroots SHM path uses a checked snapshot for CPU access to a client
buffer. Renderer-owned buffers retain direct access. A fault on client backing
fails the access instead of attempting to replace mappings in a SIGBUS handler.

`make -j32 test-wlroots` boots a disposable image and checks Pixman rendering
through a wlroots headless output. It checks pixel readback, frame commit,
and rejection of a real Wayland client buffer whose backing was truncated.
For nested-output and toolkit coverage, see [interoperability](#wayland-w8).
See [latency and background progress](#wayland-w9) for tests under load.

### Toolkit and output interoperability {#wayland-w8}

Run `make -j32 test-wayland-w8 IOMMU_TEST_VENDOR=amd LTO_DEFAULT=1` or use
`IOMMU_TEST_VENDOR=intel`. The target runs the three guests sequentially.

| Fixture | Checks |
| --- | --- |
| `test-wlroots` | Two nested Pixman outputs become separate parent windows. One changes size while the other stays visible. Capture checks the changed bounds and the surviving peer. |
| `test-wayland-egl` | GLFW 3.5.1 opens a GLES 2 window through EGL and resizes it for fullscreen. Host capture checks VirGL pixels. A held key checks press, release, text and repeat. An XKB probe composes `é` using the packaged locale tables. |
| `test-wayland-login` | The root text VT changes the physical mode, then a fresh graphical session reports the accepted dimensions. The client checks `wl_output` identity, scale, completion and release at 1920×1080 and 1280×720. |

The GLFW port uses eager library loading, native shared-memory buffers, and
monotonic deadlines in the ordinary Wayland poll loop. It snapshots the
version-5 keyboard keymap through Tunix's checked copy. The port uses evdev
numbers for Wayland input events. [Runtime loader retirement](runtime-loader.md#lifetime-and-synchronization)
keeps Mesa's exit callbacks mapped through GLFW teardown. `libxkbcommon0`
installs X.Org's Compose tables through `libx11-data`. X.Org maps `C.UTF-8`,
`C.utf8` and `en_US.UTF-8` to the same UTF-8 Compose table.
[GLFW](https://github.com/glfw/glfw/releases/tag/3.5.1).

The nested wlroots backend negotiates the parent's compositor version. At
version 1 it submits full surface-local damage for its unscaled SHM output.
Version 4 parents still receive buffer damage. The single-output fixture tests the base compositor. For multiple physical
scanouts, see [TVVT output management](tvvt-session.md#frames-and-output-changes).

## Desktop latency and frame pacing {#wayland-w9}

Run `make -j32 benchmark-wayland-w9 IOMMU_TEST_VENDOR=amd` on the Ryzen
host. It boots the production wlroots desktop with TVVT, Quickshell, Mesa and
VirGL. The observer injects one key at a time and waits for the resulting
test-window or terminal pixel change. Save the raw RFB observations and
affinity reports under `TVVT_NATIVE_RESULTS`.

| Setting | Measurement |
| --- | --- |
| `TVVT_W9_LOADS="idle cpu io gpu"` | Idle control, one arithmetic worker per vCPU, file overwrites with `fdatasync`, and offscreen GLES rendering with a fence every four draws. |
| `TVVT_W9_LOADS=render` | Exercise input and visible feedback while one unpaced EGL window per vCPU competes for rendering and presentation. Check the worker counts and frame totals as well as input latency. |
| `TVVT_W9_TRACE=1` | Join GUI commits and terminal PTY reads with desktop dispatch, upload, composition, snapshot export and driver reply. Keep traced results separate from external latency comparisons. |
| `TVVT_W9_ANIMATION=240` | Record visible GLFW EGL swap intervals and application CPU time at windowed and fullscreen sizes. |
| `TVVT_W9_TUNING="kern.sched.request_ns=1000000"` | Apply runtime tuning to the disposable guest before timing. Use distinct result directories for each trial. |

The GPU load checks an actual framebuffer pixel and verifies accelerated
execution on its own EGL display before timing. The Linux comparison guest
checks the renderer requested by its harness.
Each worker reports useful progress and consumed CPU time. The Linux reference
uses the same SHM GUI probe and background loads on Weston through
`tools/wayland_linux_initrd.sh` and `tools/wayland_linux_latency.py --load`.
The terminal workload uses TVVT. Compare guests sequentially with the same
mode, vCPU and helper placement, GPU frontend and host load. The RFB clock
includes frontend polling and transport. The guest trace ends at device-command
completion. Physical input-to-panel timing needs a separate measurement.

VirGL charges private objects and transient state against a growable
reservation. Transferable resources retain individual lifetime references.
The driver returns charges after hardware retirement. For an EGL snapshot,
include the full GPU blit into a private destination in the cost of publishing
the immutable image.

## Keyboard delivery latency {#wayland-key-latency}

`benchmark-wayland-keys` measures from entry to the guest PS/2 keyboard interrupt
handler to the clock read at the start of the Wayland client's key callback.
The client maps a surface at startup and holds it unchanged throughout measurement. It keeps timestamps in RAM and reports
them after the last release. QEMU RFB and GPU presentation are outside the
timing interval.

| Guest | Start timestamp | End timestamp |
| --- | --- | --- |
| Tunix / wlroots desktop | At entry to the PS/2 driver IRQ handler, before the status and data port reads | Client `CLOCK_MONOTONIC` at the beginning of `wl_keyboard.key` |
| Linux / Weston | Tracefs monotonic timestamp at entry to `i8042_interrupt`, before the same port reads | Same client callback and clock |

The Linux launch uses `i8042.direct` to match Tunix's raw scan set 2. Release
timing starts at the handler invocation that reads the final break byte.
Tunix associates each byte drained with the entry timestamp for its IRQ.
Linux traces `serio_interrupt` separately to identify the byte and associates
it with the preceding i8042 handler on that CPU. The harness checks
every scan byte and client edge against the injected WASD sequence. Each
case discards 64 warmup presses and preserves press and release samples
separately. Tunix reads the shared diagnostics between batches while the
guest keeps running. Linux tracefs timestamps have microsecond precision.
The Tunix build enables diagnostic scheduler/input tracing. Add
`TVVT_W9_TRACE=1` to record when wlroots forwards each press. The fixture
checks the focused probe's key order, timestamps and sample count. Times
from both guests measure their native desktop stacks. Weston kiosk and TVVT
with Quickshell can do different amounts of background work. The earlier W4
trace starts at Tunix's normalized report, after its PS/2 worker has decoded
the byte. [Linux i8042 driver](https://codebrowser.dev/linux/linux/drivers/input/serio/i8042.c.html#i8042_handle_data)

```sh
make -j32 benchmark-wayland-keys IOMMU_TEST_VENDOR=amd \
    TVVT_W9_LOADS='idle cpu io gpu' TVVT_INTERACTIVE_SAMPLES=1024 \
    TVVT_KEY_PATTERN=paced TVVT_KEY_SEED=271 \
    TVVT_NATIVE_RESULTS=build/key-response/tunix-paced

python3 tools/wayland_linux_latency.py "$KERNEL_IMAGE" "$LINUX_INITRD" \
    build/key-response/linux-paced-cpu --keys paced --seed 271 --load cpu --samples 1024
```

Build the reference image with `tools/wayland_linux_initrd.sh`. Supply the
base initrd, unpacked Weston packages, seatd executable, matching kernel
module version and output directory in that order.
Run Linux for each load, and use `burst` on both guests to test groups
of up to six keys against the same competitors. The runner retains input-edge
JSONL, percentile summaries, worker progress and verified host affinity.
Pass the JSONL files for repeats of the same workload to
`python3 tools/wayland_key_latency.py` to pool the measured edges.
