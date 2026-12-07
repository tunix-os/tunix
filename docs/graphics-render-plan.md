# VirGL, EGL and Wayland implementation plan {#graphics_render_plan}

The first three milestones are an offscreen Mesa triangle, an upstream Wayland shared-memory window, and an accelerated Wayland EGL window. Each isolates a different failure domain. G2/G3 have qualified the QEMU **2D** console and driver restart. The stages and recovery behaviors below are proposed qualification targets.

## Ownership

The kernel retains PCI, DMA isolation, IRQs, descriptor rights and device retirement. One userspace GPU driver per device owns queues, contexts, resources and fences. Mesa compiles shaders and batches commands in the application. Render authority alone permits neither modesetting nor reading other clients' buffers. The [display contract](display-contract.md) continues to govern output leases.

Init can delegate the console for R0–R4. Introduce display-srv when the console and a graphical session first compete for physical output. It selects the holder of seat and output leases. Drivers and input-srv enforce them locally. User-srv establishes session identity. Terminal-srv owns text VTs, PTYs and canonical cells. The compositor runs as a session process and owns window state, focus and composition.

An ordinary frame goes from client Mesa to the GPU driver. The application commits a buffer reference over Wayland. The compositor submits its own rendering and presents under its output lease. Init, user-srv and display-srv take no per-frame calls.

## Rendering track

1. **R0 — Qualify the host.** Add an opt-in build requiring virglrenderer and a GL-enabled GTK launch using virtio-vga-gl on the existing protected PCIe topology. With one QEMU binary and virtual device configuration, verify a textured draw and readback in a Linux guest; record capsets and guest/host renderer identities to distinguish hardware from software fallback. Check Tunix 2D login, resize, Vim and actual pixels on the GL device. Run Intel and AMD virtual IOMMU cases sequentially.
2. **R1 — Prove protected 3D transport in a trusted fixture.** Discover capsets and versions. Retain inline console commands; replace the 2D layout's 56-byte assumption with request-sized charged staging for larger commands and replies. Implement contexts, resource create/attach, transfer, submit, fences and teardown. Audit the fork's TO_DEVICE backing mapping, including unmap and dirty accounting, before enabling host-to-guest readback. Use dedicated writable transfer storage and verify denied access and nonidentity mappings. Check odd strides, partial regions, concurrent submissions, allocation failure and reset. Before fixing an export ABI, have one context render and another sample the same allocation; exercise acquire and release edges.
3. **R2 — Open rendering to applications.** Admit process-bound contexts for a provider incarnation. Charge backing, host resources and outstanding submissions. Use logical producer lanes, batched kicks, reserved completion capacity and fair scheduling independent of capacity. Snapshot mutable control/command bytes once. Audit embedded VirGL resource references, context attachment, transfers and queries against the pinned renderer. Validate or translate names where context scoping is insufficient. General enrollment requires two unprivileged clients with proven separation. Export attenuated leaf descriptors for individual allocations with immutable layout and usage rights. Track submission-specific dependencies, device loss and retirement. Test competing clients, stalled consumers, provider restart, client death and reclamation.
4. **R3 — Port Mesa and surfaceless EGL.** Pin Mesa, separate host generators from target libraries, and package qualified prebuilts through tpkg. Reuse Gallium VirGL, shader compilation and GL/GLES state tracking. Adapt device discovery, loader assumptions, resource management, command buffers and fence waits to Tunix. Qualify a packaged GLES textured triangle and desktop GL over EGL using public headers. Check multiple contexts, threads, blending, render-to-texture, readback and selected upstream tests against Linux VirGL.
5. **R4 — Present rendered buffers.** Start with one supported format on one device. Distinguish private textures, shareable composition inputs and scanout allocations. A native harness presents offscreen EGL output using a scoped display lease. Exercise resize, crash and console restoration. Allow a measured GPU blit when needed. Verify no full-frame CPU readback/re-upload in the accelerated path. Wayland EGL will supply the first public window platform.

## Wayland track

W0 and headless W1 can proceed independently once the R2 rights design has been reviewed. Keep application-facing protocols faithful to upstream. Place Tunix-specific adaptation in Mesa, seat/output backends and object import.

| Stage | Implementation and exit gate |
| --- | --- |
| W0 — Libraries and wire | Port libwayland-client/server, scanner and pinned protocol XML. Exercise pathname Unix streams, FD ordering across short writes and coalesced messages, CLOEXEC, disconnect, backpressure and event-loop readiness. Check each advertised FD type against Tunix transfer rights. |
| W1 — Software windows | Evaluate Weston/libweston with a headless software renderer, then a native output backend. Implement core surfaces, regions, outputs, wl_shm and xdg-shell with a protected per-user runtime directory. Run upstream SHM clients, overlap windows, configure/resize/repaint and survive a client truncating its pool. Require output leasing and VT restoration before physical presentation. |
| W2 — Interactive seat | Start with injected input. Delegate an active session's seat, add keyboard and pointer delivery from input-srv, and port libxkbcommon and keymaps. Verify focus, modifiers, repeat, mouse input, VT switching and logout with two windows and separate sessions. |
| W3 — Accelerated windows | Connect Mesa Wayland EGL and wl_egl_window to the shared allocation/fence path. Prototype upstream import first. Use a standard protocol if Tunix can honor its format, device identity and synchronization semantics; otherwise document a small private Mesa/compositor import extension producing ordinary wl_buffers. Run upstream simple-shm and simple-egl together, then a toolkit app. Verify alpha, occlusion, resize, frame callbacks, release and restart. |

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

Expect the closest Linux-guest comparison for GPU-bound batches. Small draws, synchronous readback, first-frame wakeup and a compositor competing with a bulk renderer expose different costs. No Tunix 3D performance baseline exists yet.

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
