# VirGL, EGL and Wayland {#graphics_render_plan}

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

## Performance evidence

GPU-bound batches are the first candidate for a matched Linux-guest throughput comparison. Small draws, synchronous readback, first-frame wakeup and a compositor competing with a bulk renderer exercise different costs. The R4 timing below measures fenced presentation of a retained frame. The comparative benchmarks remain future work.

| Sequential comparison | Record |
| --- | --- |
| Offscreen GPU-heavy and small-draw CPU-heavy scenes | Matched Linux/Tunix guests, same QEMU, VirGL caps, Mesa revision where practical, GPU, resolution and vCPU placement. Record throughput, CPU per frame, submissions, kicks, validation/staging bytes and host renderer CPU. |
| Fullscreen versus composited 1080p | Frame-time p50/p95/p99, missed refreshes, blits, uploads, readbacks and total bytes. At 1080p60 one full XRGB readback and re-upload per frame costs about 1 GB/s of pixel traffic. |
| Idle desktop, bulk renderer and parallel build | Idle-to-first-visible and input-to-visible latency, compositor runnable delay, queue depth and fence waits. Characterize capture overhead and keep it outside throughput tests. |

Allow multiple batches in flight and explicit low-latency flush. Wake on readiness transitions and drain available batches per turn. Workers remain migratable. Require recovery gates and measurements before enabling accelerated demo by default.

Upstream references: [QEMU virtio-gpu](https://www.qemu.org/docs/master/system/devices/virtio/virtio-gpu.html), [Mesa EGL](https://docs.mesa3d.org/egl.html), [VirGL](https://docs.mesa3d.org/drivers/virgl.html), [Wayland architecture](https://wayland.freedesktop.org/docs/book/Architecture.html) and [libweston](https://wayland.pages.freedesktop.org/weston/toc/libweston.html).

## Wayland software-window implementation

The ports pin Wayland 1.25.0, wayland-protocols 1.45, Pixman 0.46.4 and
Weston's 14.0.2 software test client. The host scanner generates bindings
from the pinned XML and the native scanner ships in libwayland-bin. The
Wayland packages are opt-in.

| Layer | Tunix implementation |
| --- | --- |
| Connection | Pathname Unix streams under a directory owned by the session user with mode 0700. Message and FD framing use upstream libwayland. The kernel checks rights on each transferred descriptor. |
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

`make -j32 test-wayland-wire` checks the native libraries, UNIX ancillary data,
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
| `startwayland --gpu -- program` | Selects accelerated composition on a VirGL-capable GPU. |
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

Mesa 26.3.1 implements `EGL_PLATFORM_WAYLAND_KHR` using `wl_egl_window` and the
qualified native VirGL transport. Tunix advertises `tunix_buffer_manager_v1`
from `tunix-wayland-protocols`. It receives an immutable sample-only allocation
descriptor and creates a normal `wl_buffer`. The descriptor must match the
compositor's render provider. This protocol exposes Tunix allocation and
lifetime semantics. A compositor must implement it to accept these EGL buffers.

| Stage | Ownership and cost |
| --- | --- |
| Client swap | Mesa makes a fenced GPU snapshot from the writable drawable. A client can have one submitted snapshot per window pending release. Frame callbacks pace swap interval 1. Interval 0 skips callback pacing and still respects buffer release. |
| Compositor import | The compositor imports a sample-only texture. Each committed surface retains its immutable sample independently of the Wayland buffer object. The provider checks device incarnation and import rights. |
| Composition | GLES blends premultiplied XRGB8888 and ARGB8888 windows. Damage limits repaint. Software buffers upload changed rectangles. Native EGL windows need no CPU pixel copies. |
| Output | The compositor exports a fenced snapshot of its composition target. The output lease selects the snapshot for scanout. This first path uses two GPU snapshots per composited EGL frame. Completion tracks device command retirement. It supplies no vblank timestamp. |

`test-wayland-egl` checks compositor crash and replacement, then captures a
mixed 1920×1080 scene with independently colored client, overlap and exposed
regions. It rejects a software client buffer beyond the provider's texture
dimensions and verifies that other clients continue. It also runs Weston's
SHM and EGL examples together and renders microui through EGL. The host trace
checks GPU submissions and zero guest pixel readback.
Run it sequentially with virtual AMD-Vi and VT-d on a VirGL-enabled QEMU build.
The fixture qualifies one GPU and one output. Multi-GPU buffer negotiation,
additional formats and a matched Linux frame-time comparison are future work.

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

Tunix packages wayland-protocols 1.50 and wlroots 0.20.2 with the Pixman renderer,
headless and nested Wayland backends, and shared-memory allocation. The build
uses Wayland 1.25 and the native build-host scanner. libdrm supplies the format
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
host. It boots the production wlroots desktop with TVVT, Waybar, Mesa and
VirGL. The observer injects one key at a time and waits for the resulting
test-window or terminal pixel change. Save the raw RFB observations and
affinity reports under `TVVT_NATIVE_RESULTS`.

| Setting | Measurement |
| --- | --- |
| `TVVT_W9_LOADS="idle cpu io gpu"` | Idle control, one arithmetic worker per vCPU, ext2 overwrites with `fdatasync`, and offscreen GLES rendering with a fence every four draws. |
| `TVVT_W9_TRACE=1` | Join GUI commits and terminal PTY reads with desktop dispatch, upload, composition, snapshot export and driver reply. Keep traced results separate from external latency comparisons. |
| `TVVT_W9_ANIMATION=240` | Record visible GLFW EGL swap intervals and application CPU time at windowed and fullscreen sizes. |
| `TVVT_W9_TUNING="kern.sched.request_ns=1000000"` | Apply runtime tuning to the disposable guest before timing. Use distinct result directories for each trial. |

The GPU load checks a real framebuffer pixel and requires VirGL before timing.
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
with Waybar can do different amounts of background work. The earlier W4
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
