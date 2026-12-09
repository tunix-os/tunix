# VirGL, EGL and Wayland implementation plan {#graphics_render_plan}

The milestones are an offscreen Mesa triangle, an upstream Wayland shared-memory window, and an accelerated Wayland EGL window. Each isolates a different failure domain. G2/G3 qualified the QEMU 2D console and driver restart. R3/R4 qualified offscreen rendering and presentation under an init-owned output lease.

## Ownership

The kernel retains PCI, DMA isolation, IRQs, descriptor rights and device retirement. One userspace GPU driver per device owns queues, contexts, resources and fences. Mesa compiles shaders and batches commands in the application. Render authority alone permits neither modesetting nor reading other clients' buffers. The [display contract](display-contract.md) continues to govern output leases.

Init delegates the output for the rendering and software-window fixtures. Introduce display-srv when the console and a graphical session first compete for physical output. It selects the holder of seat and output leases. Drivers and input-srv enforce them locally. User-srv establishes session identity. Terminal-srv owns text VTs, PTYs and canonical cells. The compositor runs as a session process and owns window state, focus and composition.

An ordinary frame goes from client Mesa to the GPU driver. The application commits a buffer reference over Wayland. The compositor submits its own rendering and presents under its output lease. Init, user-srv and display-srv take no per-frame calls.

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
| Compositor | Revoke input and presentation locally. Restore a text VT or start a fresh session compositor. Clients lose their connections and must reconstruct windows if they support reconnect. |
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
tunix-compositor --socket "$WAYLAND_DISPLAY" &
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
| `startwayland` | Opens the wlroots desktop with TVVT and Waybar when the desktop packages are installed. |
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
[Tunix Virtual VT guide](tvvt.md).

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

For the wlroots desktop with Waybar and TVVT, use
[`benchmark-tvvt-interactive`](tvvt.md#desktop-interactivity-benchmark).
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
W9 repeats the baseline under CPU, I/O and GPU competition and tests candidate
scheduler, service and driver changes against the measured slow intervals.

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

On first damage after idle, `schedule()` in the Tunix compositor arms a
relative timer for an entire refresh interval, rounded up to milliseconds.
At 60 Hz this introduces 17 ms even when no frame is in flight. A W9
experiment should compare immediate repaint after idle with refresh-aware
pacing during continuous updates. Measure CPU per frame and background
progress as well as latency. Scheduler request-length experiments address a
different question: how much extra time runnable tasks wait under competition.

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
