# VirGL, EGL and Wayland implementation plan {#graphics_render_plan}

The milestones are an offscreen Mesa triangle, an upstream Wayland shared-memory window, and an accelerated Wayland EGL window. Each isolates a different failure domain. G2/G3 qualified the QEMU 2D console and driver restart. R3/R4 qualified offscreen rendering and presentation under an init-owned output lease.

## Ownership

The kernel retains PCI, DMA isolation, IRQs, descriptor rights and device retirement. One userspace GPU driver per device owns queues, contexts, resources and fences. Mesa compiles shaders and batches commands in the application. Render authority alone permits neither modesetting nor reading other clients' buffers. The [display contract](display-contract.md) continues to govern output leases.

Init delegates the output for the rendering and software-window fixtures. In production, display-srv coordinates seat and output handoff between the console and the foreground graphical session. Drivers and input-srv enforce the grants locally. User-srv establishes session identity. Terminal-srv owns text VTs, PTYs and canonical cells. The compositor runs as a session process and owns window state, focus and composition.

The application submits work through Mesa and commits a buffer reference
over Wayland. The compositor presents under the target monitor's lease.
It can submit an eligible fullscreen buffer directly or render a composed
image. Init, user-srv and display-srv stay out of the per-frame path.

## Rendering track

1. **R0 — Qualify the host.** Add an opt-in build requiring virglrenderer and a GL-enabled GTK launch using virtio-vga-gl on the existing protected PCIe topology. With one QEMU binary and virtual device configuration, verify a textured draw and readback in a Linux guest; record capsets and guest/host renderer identities to distinguish hardware from software fallback. Check Tunix 2D login, resize, Vim and actual pixels on the GL device. Run Intel and AMD virtual IOMMU cases sequentially.
2. **R1 — Prove protected 3D transport in a trusted fixture.** Discover capsets and versions. Retain inline console commands; replace the 2D layout's 56-byte assumption with request-sized charged staging for larger commands and replies. Implement contexts, resource create/attach, transfer, submit, fences and teardown. Audit the fork's TO_DEVICE backing mapping, including unmap and dirty accounting, before enabling host-to-guest readback. Use dedicated writable transfer storage and verify denied access and nonidentity mappings. Check odd strides, partial regions, concurrent submissions, allocation failure and reset. Before fixing an export ABI, have one context render and another sample the same allocation; exercise acquire and release edges.
3. **R2 — Open rendering to applications.** Admit process-bound contexts for a provider incarnation. Charge backing, host resources and outstanding submissions. Use logical producer lanes, batched kicks, reserved completion capacity and fair scheduling independent of capacity. Snapshot mutable control/command bytes once. Audit embedded VirGL resource references, context attachment, transfers and queries against the pinned renderer. Validate or translate names where context scoping is insufficient. General enrollment requires two unprivileged clients with proven separation. Export attenuated leaf descriptors for individual allocations with immutable layout and usage rights. Track submission-specific dependencies, device loss and retirement. Test competing clients, stalled consumers, provider restart, client death and reclamation.
4. **R3 — Port Mesa and surfaceless EGL.** Pin Mesa, separate host generators from target libraries, and package qualified prebuilts through tpkg. Reuse Gallium VirGL, shader compilation and GL/GLES state tracking. Adapt device discovery, loader assumptions, resource management, command buffers and fence waits to Tunix. Qualify a packaged GLES textured triangle and desktop GL over EGL using public headers. Check multiple contexts, threads, blending, render-to-texture, readback and selected upstream tests against Linux VirGL.
5. **R4 — Present rendered buffers.** Start with one supported format on one device. Distinguish private textures, shareable composition inputs and scanout allocations. A native harness presents offscreen EGL output using a scoped display lease. Exercise resize, crash and console restoration. Allow a measured GPU blit when needed. Verify no full-frame CPU readback/re-upload in the accelerated path. Wayland EGL will supply the first public window platform.

## Wayland track

Keep application-facing Wayland protocols faithful to upstream. Place Tunix-specific adaptation in Mesa, seat/output backends and object import. W0 and W1 establish the wire protocol and software-window path for the later seat and accelerated backends.

| Stage | Implementation and exit gate |
| --- | --- |
| W0 — Libraries and wire | Port libwayland-client/server, scanner and pinned protocol XML. Exercise pathname Unix streams, FD ordering across short writes and coalesced messages, CLOEXEC, disconnect, backpressure and event-loop readiness. Check each advertised FD type against Tunix transfer rights. |
| W1 — Software windows | Evaluate Weston/libweston with a headless software renderer, then a native output backend. Implement core surfaces, regions, outputs, wl_shm and xdg-shell with a protected per-user runtime directory. Run upstream SHM clients, overlap windows, configure/resize/repaint and survive a client truncating its pool. Require output leasing and VT restoration before physical presentation. |
| W2 — Interactive seat | [Interactive seat](#interactive-seat) covers injected and hardware-routed input, keymaps, focus, VT switching and session teardown. |
| W3 — Accelerated windows | [Accelerated EGL windows](#accelerated-egl-windows) covers Mesa EGL, the private allocation import, mixed windows and compositor recovery. |

Keep render completion, safe buffer reuse, presentation submission and measured display time distinct. A frame callback invites more work. It cannot release storage that a compositor or scanout still reads. The later Intel driver can reuse these contracts and tests; GPU address spaces, command isolation, modesetting and reset require independent physical qualification.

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

## R0 and R1 qualification on Ryzen

Build the fork with `QEMU_VIRGL=1 QEMU_BUILD_JOBS=32 make -j32 qemu-build`.
Use `make demo QEMU_VIRGL=1` for the GL-enabled GTK launch. The Linux reference
can be repeated with `tools/virgl_linux_reference.sh KERNEL_IMAGE MODULE_VERSION intel`
or with `amd`. The kernel image must be readable and match the installed modules.

| Guest and device | Observation |
| --- | --- |
| Linux 7.0.0-48-generic, protected Q35 VirGL | Both IOMMU models reached the textured draw and pixel readback marker. Mesa reported VirGL on host radeonsi, GLES 3.2 and EGL 1.5. Capset 1 advertised version 1 and 308 bytes. Capset 2 advertised version 2 and 1408 bytes. |
| Tunix production 2D console on the GL device | AMD and Intel virtual IOMMU runs showed Fira Code pixels, login, interactive Vim and htop. Vim observed 160×45 at 1280×720 and 240×67 at 1920×1080. These exercise the existing console transport. |
| Linux guest shutdown | QEMU now retains its GBM native display through EGL termination. The reference exited cleanly on both virtual IOMMUs after checking every pixel. Destroying GBM first had caused a reproducible host SIGSEGV after guest S5. |
| Tunix 3D fixture | Both virtual IOMMUs passed capset payload fetch, two fenced contexts, partial 3×2 upload and readback at a 28-byte row stride, and two scaled blits through a shared 7×5 texture. Pixel and row-padding checks ran inside the guest and repeated after driver restart. |
| Protected readback audit | The fork checks both DMA directions for attached 3D backing, retains matching translations until detach and marks writable pages dirty on release. 2D fronts supply a read-only iovec during upload. |


Run `make -j32 test-virtio-gpu-guest QEMU_VIRGL=1 IOMMU_TEST_VENDOR=amd` and
repeat with `intel`. Automated GL pixel capture uses EGL-headless, a private VNC
socket, vncdotool and ImageMagick. The interactive launch uses GTK.

| R1 lifetime or isolation gate | Evidence |
| --- | --- |
| Command staging | The fixture fetches each capset into a request-sized, page-rounded private DMA allocation. The kernel charges the driver, returns a driver-only VA and invalidates translations before freeing the pages. Inline console commands retain their original slots. |
| Permission and address checks | Before enabling bus mastering, the fixture reads both hardware-format leaves and checks nonidentity addresses, read/write transfer access and read-only scanout access. A valid renderer connection also attempts to enroll the private transfer page and must receive `EINVAL`. |
| Pressure and concurrency | `test-virtio-gpu-queue` fails the snapshot allocation before publication, retries the same fence, collects out of order and exercises an 8,193-byte reply in a separate mapping. Replacing that mapping with a submission outstanding must fail. |
| Reset | The retiring driver publishes two fenced 3D submissions, kicks once and relinquishes its queue with both completions uncollected. Init restarts it. The replacement must repeat the rendered pixel checks and restore scanout. The fixture does not depend on hanging the host GPU. |

## R2 application qualification

The [offscreen render contract](display-contract.md#offscreen-application-rendering)
describes the application ABI. Two ordinary processes under UID 65534 exercise
the production provider on a GL-enabled QEMU device. The tests use the same
host GPU with AMD and Intel virtual IOMMUs.

| Case | Guest assertion |
| --- | --- |
| Cross-process rendering | Each process creates and clears a private texture. A sample-only FD crosses a Unix socket. The receiver blits from it, reads back the resulting pixels and checks their values. Upload through the sample-only FD fails. |
| Submission | A stale writer/sequence pair and a batch with an invalid final blit both fail. A valid filled batch succeeds. A separate upload/download round trip checks nonuniform BGRA8 values. |
| Pressure | Oversized lane reservations fail on the service budget. An undrained reply lane can resume in sequence while its peer continues submitting. |
| Retirement | A fork child cannot use the inherited endpoint. A killed client leaves an explicitly exported allocation live. Killing the provider wakes a connected client, and a replacement rejects the previous incarnation's leaf. |
| 2D fallback | The production 2D device runs the ordinary scanout test and publishes no render endpoint. |

Typed operations and the Mesa transport share provider admission and backing
accounting. Batches may queue at the client transport. The driver collects each
submission's hardware fence before dispatching the next one.

## R3 and R4 qualification

The native packages use the Mesa 26.3.1 surfaceless EGL frontend and Gallium
GL state tracker. The VirGL winsys uses process-bound Tunix render connections.
The optional `MESA_VIRGL=1` build admits the reviewed graphics command profile.
Set `GALLIUM_DRIVER=virpipe` in an application to select it. The ordinary
software baseline uses softpipe. Both profiles use public EGL and GLES headers.

| Check | Implementation and evidence |
| --- | --- |
| Native build | Meson separates host generators from target libraries. The port installs ELF libraries with the Tunix loader ABI and SHSTK. The result is reusable through tpkg. |
| Render correctness | `test-mesa-egl` runs concurrent desktop GL and GLES contexts. Both draw a textured triangle into an offscreen texture, check every pixel, repeat with additive blending, and check readback. Hardware runs verify the VirGL renderer. |
| Isolation and scaling | Each lane uses local resource names. The driver snapshots a packet into private DMA staging, translates embedded resource references and validates the whole submit. Texture pixels, private buffers and state objects have lifetime charges. Lane extents and resources grow on demand. The owner checks one request per ready connection per pass. One command submit can carry a full Mesa VirGL command buffer, including the transfer tail. |
| EGL publication | An unprivileged process exports a sample-only, fenced BGRA8 snapshot from an EGLImage. It sends the leaf over SCM_RIGHTS. The driver can drop the producer's entire context while the snapshot remains live. |
| Scanout | PID 1 reserves one output and presents the exported texture. The fixture kills the renderer, verifies a resize to 1920×1080 by capturing output pixels, observes zero guest pixel transfers across the presentation run, and returns to a working BusyBox console. |
| Performance | On Ryzen QEMU with Mesa 26.3.1, 120 fenced 1920×1080 presentations of an already exported texture took 150 ms with virtual AMD-Vi and 153 ms with virtual VT-d. These unpinned functional runs measure control-to-device completion for static content. They exclude rendering, export and vblank. The same textured draw and blending check passed in a Linux VirGL guest with both remappers. |
| Profile scope | The initial Mesa transport handles single-level 2D textures and buffers, direct graphics draws and the associated state. Expanded formats, GPU queries, optional shader stages and conformance testing require coverage of their wire and lifetime rules. |

The driver makes one GPU snapshot blit at EGL export and then can select that
snapshot directly for scanout. A mutable source uses the driver's
double-buffered GPU blit path. Both presentation paths keep the frame on the
GPU. Pixel downloads remain explicit.

An accelerated compositor needs a writable GPU target and a release event
based on scanout retirement. The native EGL export returns
a Tunix allocation FD. It can travel over Wayland's standard FD transport.
Linux dma-buf import requires a separate backend or compatibility contract.
The current EGL export is a snapshot. A future shared-buffer export can avoid
that blit once the client and compositor negotiate ownership and release.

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

The wire and headless scene tests passed under KVM on Ryzen. The output test
passed with virtual AMD-Vi and VT-d, including captured software scanout,
restored terminal input and clean ext2 shutdown in each guest.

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
switch, and repeats the session under a different unprivileged UID. Both virtual
IOMMU vendors passed on the Ryzen KVM host, including the mixed USB/PS/2 hotplug
regression.

The fixture starts through signed init. On an installed graphical system,
log in on a physical VT and run `startwayland`. Absolute pointing devices
and client-defined cursor images remain future work.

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
[terminal guide](tvvtt.md) and [validation report](tvvt-validation.md).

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
The fixture passed on the Ryzen KVM host with both virtual AMD-Vi and VT-d.
Run it sequentially with each vendor on a VirGL-enabled QEMU build.
The fixture qualifies one GPU and one output. Multi-GPU buffer negotiation,
additional formats and a matched Linux frame-time comparison are future work.

## W4 graphical latency baseline

The benchmark measures how long an isolated key press takes to change a pixel
in QEMU's RFB frontend. The same SHM client runs on Linux and Tunix. It
prepares immutable colored buffers before measurement and commits the next
color on each press. The host injects one PS/2 key at a randomized phase and
waits for the corresponding RGB value. After 64 warm-up presses, every trial retains 1,000 matched
responses. A missing color fails the run. The measurement includes QEMU's
frontend update cadence; it cannot establish input-to-photon time on a panel.

| Run | Evidence |
| --- | --- |
| `make -j32 benchmark-wayland-interactive IOMMU_TEST_VENDOR=amd` | Full-LTO Tunix build, stock compositor, native input and GPU services. Raw observations, affinity and guest logs live in `build/wayland-latency/output-results`. |
| Same command with `WAYLAND_LATENCY_TRACE=1` | Separate instrumented compositor and client, plus scheduler input trace. `trace-results/guest-frames.json` joins dispatch, commit, paint, presentation call and driver reply by sequence. `input-tail.json` retains the last 32 key-down report/fetch/publication chains and worker wake/dispatch stamps. |
| Linux comparison | Weston kiosk shell, DRM/KMS, libinput and Mesa VirGL. Use the same QEMU binary, frontend, vCPU placement, memory, guest resolution, input sequence and observer. Record differences in guest compositor and Mesa version. |

Run VMs sequentially with the host idle. The fixture reserves a separate LLC
for QEMU renderer helpers when available. Radeon Mesa can adjust its own
worker affinity after launch, so the runners verify placement at the
measurement boundary. Only host QEMU threads are pinned.

The Linux fixture extends the [R0 Linux initramfs](#r0-and-r1-qualification-on-ryzen).
Supply an extracted distro Weston/libweston prefix, the matching seatd
executable, and the module version for the Linux test kernel. The script uses
the host's udev and XKB data. The Tunix build uses the same Meson, scanner and
native compiler package inputs as the existing graphics ports.

```sh
tools/wayland_linux_initrd.sh build/virgl-linux/initrd.zst "$WESTON_PREFIX" \
    "$SEATD" "$KERNEL_VERSION" build/wayland-latency-linux
python3 tools/wayland_linux_latency.py "$KERNEL_IMAGE" \
    build/wayland-latency-linux/initrd.zst build/wayland-latency-linux
python3 tools/wayland_latency_summary.py build/wayland-latency-linux/linux.jsonl
python3 tools/wayland_latency_summary.py build/wayland-latency/output-results/latency.jsonl
python3 tools/wayland_latency_summary.py build/wayland-latency/trace-results/latency.jsonl \
    --guest-frames build/wayland-latency/trace-results/guest-frames.json
```

The host also times 32 forced updates of an unchanged pixel. These characterize
the observer. They use different RFB update semantics and cannot be subtracted
from input latency. Guest intervals use the guest monotonic clock throughout.
Driver reply includes the scoped presentation RPC and fenced output work.
Physical input-to-light measurement belongs with native display qualification.

Use [`benchmark-tvvt-shell`](tvvt-validation.md#measuring-the-panel) for
the current Quickshell desktop. To reproduce the earlier Waybar workload, use
[`benchmark-tvvt-interactive`](tvvt-validation.md#desktop-interactivity-benchmark).
It exercises the production Pixman and VirGL renderers with both idle and
CPU-loaded GUI and terminal redraws.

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

W7 packages wayland-protocols 1.50 and wlroots 0.20.2 with the Pixman renderer,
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
For W8 nested-output and toolkit coverage, see [interoperability](#wayland-w8).
The production wlroots desktop was measured under CPU, storage and GPU
competition. [W9 latency and background progress](#wayland-w9)

### W8 toolkit and output interoperability {#wayland-w8}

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
Version 4 parents still receive buffer damage. The native compositor publishes
one physical output at scale 1. Multiple physical scanouts, fractional scaling
and a live physical mode change under an active VirGL lease remain follow-up work.

### Guest timing on Ryzen 9950X

The instrumented, unloaded run measured these intervals for a 96×64 SHM
window on the VirGL compositor. Each row summarizes its own samples.

| Guest interval | Median | p95 | Samples |
| --- | ---: | ---: | ---: |
| Kernel report to input-srv fetch | 5.9 µs | 7.4 µs | 32 |
| Decoded press to compositor dispatch | 9.1 µs | 9.6 µs | 32 |
| Compositor dispatch to client | 12.8 µs | 21.1 µs | 1,000 |
| Compositor receives commit to beginning paint | 17.02 ms | 17.04 ms | 1,000 |
| Composition and GPU snapshot export | 1.79 ms | 2.10 ms | 1,000 |
| Output request through driver reply | 1.29 ms | 1.56 ms | 1,000 |
| Kernel report through driver reply | 20.19 ms | 20.76 ms | 32 |

This baseline predates the W9 frame pacing change. The standalone compositor
used to wait a full refresh interval after the first damage, including after
idle. It now coalesces the first idle repaint within the current event-loop
turn. Continuous updates wait for the remainder of the refresh interval from
the previous frame's start.

The 1,000-key W9 repeat on the same standalone fixture measured 0.009 ms
p95 commit-to-paint, compared with 17.04 ms above. Report-to-driver-reply p95
fell from 20.76 ms to 3.74 ms in the 32-key input trace, and RFB p95 fell from
47.70 ms to 30.70 ms. The repeat is in `build/wayland-w9/stock-paced`.

### Host-observed comparison

Three sequential trials per guest used the same 9950X host, QEMU fork,
virtual AMD IOMMU, two vCPUs on host CPUs 1 and 2, and 8 GiB of guest RAM.
Renderer helpers used the other LLC. Each entry is the median of the three
within-trial percentiles. An overlapping run discovered during a separate
shutdown check was excluded and the pair repeated.

| Guest at 1920×1080, 60 Hz | p50 | p95 | p99 |
| --- | ---: | ---: | ---: |
| Tunix | 33.76 ms | 47.67 ms | 49.05 ms |
| Linux/Weston | 23.54 ms | 39.23 ms | 43.58 ms |

Tunix used its native compositor and Mesa 26.3.1. Linux used Weston 14 DRM
kiosk and Mesa 26.2.4. Both used VirGL on the host Radeon GPU. The RFB
forced-refresh control was approximately 30 ms, consistent with this QEMU
frontend's base refresh interval. These figures describe isolated keystrokes
through that frontend. Dragging, loaded frame pacing and a physical panel
require separate measurements.

## W9 desktop latency and frame pacing {#wayland-w9}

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

The GPU workload exposed a descriptor limit in the render driver. Private
VirGL objects and transient state each held a descriptor for their accounting
charge. A growable reservation now accounts those objects under the existing
byte budget. The driver returns charges after hardware retirement and keeps
individual lifetime references for transferable resources. The EGL snapshot
path also uses one full GPU blit into a private destination and publishes its
immutable leaf after the copy completes.

The old driver approached 1,024 open descriptors and returned `EMFILE`
while exporting a snapshot. The replacement completed the GUI and terminal
GPU-load cases on virtual AMD-Vi and VT-d, with sustained background progress
above 3,650 draws/s on both.

### Guest measurements at 1920×1080, 60 Hz

The Ryzen 9950X VM used two vCPUs on host CPUs 1 and 2, the other LLC for
QEMU helpers, 8 GiB RAM, KVM with native MWAITX, and an AMD-Vi guest. The
traced run collected 240 samples per case after 64 warmup events. Values are
per-interval p95 in milliseconds.

| Competing work | Desktop to client | Commit to paint | Compose | Snapshot export | Driver reply | Desktop to retirement |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Idle | 0.014 | <0.001 | 0.007 | 1.83 | 1.45 | 3.22 |
| CPU | 0.082 | <0.001 | 0.006 | 7.13 | 5.08 | 12.34 |
| Storage | 0.050 | <0.001 | 0.021 | 2.00 | 1.50 | 3.58 |
| GPU | 0.047 | 4.67 | 0.022 | 2.32 | 2.04 | 7.52 |

CPU competition increased the export and present intervals much more than
client dispatch. Under GPU load, an input update sometimes waited for the
next frame before either operation began. Commit-to-paint p99 was 11–13 ms
across the four cases. These intervals include any scheduling and queue wait
that occurs inside the operation.

Two 240-sample runs with fixed 5 ms requests gave 11.10–12.34 ms p95 desktop
to retirement. Two 1 ms runs gave 5.62–9.36 ms. A 5 ms base request with
`kern.sched.short_bursts=1` gave 7.86 ms. GUI CPU-worker progress was
2.63–2.66 billion iterations/s across the trials. The improvement in the
guest appears mainly in export and driver completion. The RFB p95 shift was
smaller, and the trials leave the general scheduler default at 5 ms.

| Unloaded EGL animation | Swaps/s | p95 swap interval | Client CPU/frame | Intervals over 1.5 refresh periods |
| --- | ---: | ---: | ---: | ---: |
| Window (1280×698) | 58.73 | 17.85 ms | 50 µs | 0 of 240 |
| Fullscreen (1920×1080) | 58.38 | 18.07 ms | 52 µs | 0 of 240 |

### Linux/Weston comparison

The untraced Tunix and Linux runs used the same observer, KVM placement and
display mode with 240 matched SHM updates per load. Linux used Weston 14 with
its DRM kiosk backend. The AHCI test images were backed by host RAM. The
control for an unchanged RFB pixel was about 30 ms in both guests.

| Competing work | Tunix RFB p50 / p95 / p99 | Linux RFB p50 / p95 / p99 | Tunix background progress | Linux background progress |
| --- | ---: | ---: | ---: | ---: |
| Idle | 17.43 / 30.99 / 38.22 ms | 21.98 / 39.62 / 43.68 ms | — | — |
| CPU | 19.39 / 33.60 / 40.78 ms | 23.34 / 41.45 / 44.10 ms | 2.66 billion iterations/s | 2.74 billion iterations/s |
| Storage | 17.42 / 31.01 / 34.93 ms | 23.34 / 41.51 / 44.13 ms | 1.22 GB/s | 7.36 GB/s |
| GPU | 17.48 / 31.33 / 34.93 ms | 22.95 / 40.99 / 44.12 ms | 3,782 draws/s | 5,217 draws/s |

This comparison combines each compositor's scheduling and presentation policy
with the QEMU capture path. The storage worker overwrites a reusable 8 MiB file
with `fdatasync` after each MiB. The GPU worker reports completed 720p draws
in batches of four. Background jobs run as fast as their guest allows, so
the two guests can do different amounts of competing work.

For the Tunix terminal probe, RFB p95 was 30.09 ms idle, 34.87 ms with CPU
competition, 30.43 ms with storage competition and 30.85 ms with GPU
competition. The benchmark retains guest-stage JSON and raw RFB samples
under `build/wayland-w9` for these runs.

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

Rebuild the Linux initramfs with `tools/wayland_linux_initrd.sh` as above.
Run Linux for each load, and use `burst` on both guests to test groups
of up to six keys against the same competitors. The runner retains input-edge
JSONL, percentile summaries, worker progress and verified host affinity.
Pass the JSONL files for repeats of the same workload to
`python3 tools/wayland_key_latency.py` to pool the measured edges.

### Matched IRQ-entry comparison and tuning priorities

Each guest ran sequentially under KVM on the Ryzen 9950X with two vCPUs on
cores 1 and 2, 8 GiB, a Q35 PS/2 keyboard, AMD-Vi and 1080p60 VirGL. Both
ran the same static-window Wayland client and paced WASD sequence. Kernel
and userspace timestamps share each guest's monotonic clock. The interval
excludes time spent waiting for IRQ delivery before the guest driver runs,
and ends before the client's XKB lookup, simulation or rendering.

| Load | Client stack | Presses | Median | p95 | p99 | Over 1 ms |
| --- | --- | ---: | ---: | ---: | ---: | ---: |
| Idle | Tunix / TVVT + Waybar | 1,024 | 42.4 µs | 46.5 µs | 54.1 µs | 1 |
| Idle | Linux / Weston kiosk | 1,024 | 15.0 µs | 19.9 µs | 26.6 µs | 0 |
| Two CPU workers | Tunix / TVVT + Waybar | 2,048 | 100.3 µs | 764.3 µs | 4.50 ms | 90 |
| Two CPU workers | Linux / Weston kiosk | 2,048 | 13.6 µs | 21.1 µs | 26.2 µs | 0 |

The CPU rows pool seeds 271 and 272 with the optional Tunix compositor
probe disabled. The idle run used seed 271 and enabled that probe on Tunix.
On Linux the interval from IRQ entry to the earlier serio timestamp alone
had an 8 µs median under load. This is significant at keyboard-delivery
timescales. Absolute values include the guest's tracing overhead.

A separate Tunix CPU run enabled compositor tracing on seed 271. Of 1,024
presses, 57 exceeded 1 ms. The table assigns each slow press to its longest
individual stage. The percentiles describe all presses in that run.

| Stage | Median | p99 | Slow presses dominated |
| --- | ---: | ---: | ---: |
| IRQ entry to normalized report from PS/2 worker | 24.0 µs | 42.6 µs | 2 |
| Report publication to fetch by input-srv | 8.9 µs | 2.95 ms | 28 |
| Fetch to decoded key queued for the seat | 1.1 µs | 1.5 µs | 0 |
| Decoded key to compositor forwarding to the focused client | 52.4 µs | 2.67 ms | 16 |
| Compositor forwarding to client callback | 14.6 µs | 989.3 µs | 11 |

The wake-to-dispatch trace accounts for 96% of cumulative report-to-fetch
time. For the 57 slow presses, 73.6 of the 73.8 ms in that stage overlapped
the input worker's wake-to-dispatch interval. The compositor stamp is just
before `wlr_seat_keyboard_notify_key`. Each adjacent interval can include
queueing, flush delays and time waiting to run. They do not by themselves
establish how much CPU the compositor or the client consumed.

#### Scheduler controls and next experiments

Seed 271, 1,024 presses per run, two runnable competitors, no compositor
probe. Each row changes one runtime control from the stock configuration.

| Tunix settings | Median | p95 | p99 | Presses over 1 ms | Background iterations/s |
| --- | ---: | ---: | ---: | ---: | ---: |
| Stock 5 ms request, 50 µs dispatch protection | 99.4 µs | 973.3 µs | 4.56 ms | 50 | 2.620 billion |
| Zero dispatch protection | 60.7 µs | 2.56 ms | 4.38 ms | 147 | 2.724 billion |
| 1 ms request for all fair tasks | 61.1 µs | 122.8 µs | 774.1 µs | 9 | 2.629 billion |
| 5 ms base with 1 ms short-burst renewals | 54.6 µs | 112.6 µs | 331.4 µs | 9 | 2.736 billion |

Repeating the short-burst setting with seed 272 gave 582.8 µs p99 versus
4.14 ms at stock. Across the two seeds the setting reduced presses over 1 ms
from 90 to 17, with 5.80 ms p99.9 and sustained competitor progress.
Enqueue already requests a local reschedule or sends a remote IPI. The
scoped wakeup experiment below records time to the fair preemption check
and the resulting decision.

These runs motivated shorter interactive requests and instrumentation of the
seat and compositor boundaries. A common minimal wlroots scene on Linux and
Tunix would isolate compositor workload from differences in the two stacks.

Raw guest serial, affinity, per-edge clocks and phase breakdowns are under
`build/key-response/irq-*`. The earlier RFB and post-read results have
different timing endpoints.

#### Scoped physical-input wakeup experiment

`kern.sched.input_wakeup=1` enables the signed input worker's scoped physical
report admission. Use this with `kern.sched.short_bursts=1` to test faster
dispatch through the rest of the desktop. The short-burst and wakeup controls
are independent. [Scheduler contract](scheduler-interactive.md#physical-input-wakeups)

```sh
make -j32 benchmark-wayland-keys IOMMU_TEST_VENDOR=amd TVVT_W9_LOADS=cpu \
    TVVT_W9_TRACE=1 TVVT_KEY_SEED=271 TVVT_INTERACTIVE_SAMPLES=1024 \
    TVVT_W9_TUNING='kern.sched.short_bursts=1 kern.sched.input_wakeup=1'
```

The trace joins the first fair-policy check after the report wake to the
actual dispatch and fetch. The signed input worker sends each ready batch
before LED completion and repeat work. It can record the send timestamp.
A compositor probe records receipt of the packet and forwarding to the
focused Wayland client. The seat receive trace retains the compositor
thread's most recent wake and dispatch. The compositor also records the
last frame callback interval. Their overlap with the packet wait gives
separate evidence of runnable delay and time inside a frame callback.
`TVVT_KEY_FLUSH=1` tests flushing the focused client once
per received packet, before the compositor returns to its event loop.
Run `TVVT_KEY_POINTER=1` for mixed keyboard and mouse traffic.
That profile checks for USB reports in addition to the normalized PS/2 events.

The first implementation tested immediate preference for eligible waiters.
All rows ran two competing CPU workers with short-burst scheduling enabled.

| Activity | Samples per setting | Short bursts p99 | Short bursts plus input preference p99 |
| --- | ---: | ---: | ---: |
| Paced keys, seeds 271 and 272 pooled | 2,048 | 1.14 ms | 1.33 ms |
| Key bursts, seed 273 | 1,024 | 1.33 ms | 136 µs |
| Paced keys and relative USB mouse motion, seed 273 | 512 | 6.53 ms | 6.51 ms |

For the two paced runs, the input preference selected the input worker at
the first recorded fair decision in 1,911 of 1,912 joined samples.
Twenty-eight of 31 presses over 1 ms spent their longest interval between
the worker's publication and compositor forwarding. Both CPU competitors
sustained progress. The short-burst controls produced 27 presses over 1 ms
with approximately the same per-worker throughput. USB and PS/2
inputs share the input worker in the mixed case.

The refined policy uses an imminent ordinary scheduling boundary when one
is already due within 50 µs. In its first traced paced run, publication
to seat send was 3.45 µs at p99 and receipt to compositor forwarding was
below 2 µs at p99. The run had 12 key presses over 1 ms. Across those presses,
the last frame callback overlapped 21.34 ms of the 21.43 ms spent waiting
for the compositor to receive the seat packet. The observed runnable
interval overlapped 0.40 ms. Those intervals can overlap each other.
This supports working on synchronous frame and cursor handling before
granting the compositor preferential wakeups. The scoped input policy
remains opt-in. The final burst replay on seed 273 measured 133 µs p99
with short bursts and 551 µs with the refined input preference. Combined
competitor progress was 2.72 and 2.56 billion iterations/s respectively.
The initial burst improvement did not carry across boots and policy variants.

With CPU competition and relative mouse motion, key-down p99 was 6.61 ms
with short bursts and 6.52 ms with the refined input preference. In the
short-burst run, the compositor's last frame callback overlapped 590 of
592 ms of cumulative seat-packet delay across the 159 presses over 1 ms.
The observed compositor runnable interval overlapped 6 ms. The native
desktop uses a software cursor, so pointer motion can schedule a frame
while the benchmark client's own surface stays unchanged.

The early Wayland flush reduced pooled p99 from 1.22 ms to 593 µs in two
refined-policy repeats. Per-boot p99 moved from 1.07 to 2.63 ms for seed
271 and from 1.45 ms to 129 µs for seed 272. The two settings each measured
eight presses over 4 ms among 2,048. The fixture retains early flushing
as a diagnostic comparison.

### Earlier post-read measurements on the 9950X

These historical runs began after the port read, before decoding. Linux
stamped at serio handoff and Tunix at raw-buffer insertion. The previous
31 µs normalized-report measurement starts later still.

Three sequential trials pooled 3,072 presses and 3,072 releases per guest
and workload. Both ran Q35 with KVM, the same virtual PS/2 keyboard, 8 GiB
of RAM, and two pinned vCPUs on distinct cores in one LLC. Tunix ran the
native wlroots desktop with Waybar. Linux 7.0.14 ran Weston 14 DRM kiosk.
All injected scan bytes and client edges matched. Values are key-down
median / p95 / p99 in microseconds.

| Input and competing work | Tunix / wlroots | Linux / Weston |
| --- | ---: | ---: |
| Paced, idle | 27.5 / 50.4 / 104.5 | 6.0 / 8.5 / 12.6 |
| Paced, CPU | 92.3 / 162.6 / 4,171.7 | 5.3 / 6.1 / 7.3 |
| Paced, storage | 75.9 / 146.2 / 198.3 | 14.2 / 52.5 / 89.7 |
| Paced, GPU | 30.4 / 123.9 / 179.8 | 7.5 / 16.7 / 31.0 |
| Burst, CPU | 81.7 / 107.0 / 2,328.5 | 256.5 / 928.1 / 986.9 |

Under paced CPU load, 93 Tunix presses exceeded 1 ms, compared with zero
in the three Linux trials. Tunix's p99.9 was 8.13 ms and the maximum was
11.24 ms. In the two Tunix trials with stage traces, publication to app
callback was the largest interval for 47 of 58 presses over 1 ms. That
interval includes compositor handling and client wakeup. The key-release
p99 under the same load was 3.37 ms on Tunix and 6.4 µs on Linux.

One matched Tunix replay set `kern.sched.request_ns=1000000`. Its key-down
p99 was 1.08 ms versus 4.69 ms at the 5 ms default with the same seed.
p95 was about 0.14 ms in both runs, and CPU-worker progress was within 1%.

The CPU burst results varied between Linux boots. Linux p95 was 949 µs,
953 µs and 5.9 µs. Tunix's p95 ranged from 91.5 to 108.7 µs. CPU workers
made similar progress across the guests. The storage and GPU workers ran
at each guest's sustainable rate, which was higher on Linux in these trials.
The measured inputs use virtual PS/2 and stop at the client callback. Raw
data and the pooled summary are under `build/key-response`.
