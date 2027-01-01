# X11 applications on TVVT {#xwayland_guide}

In the [TVVT desktop](tvvt.md), run `xterm`, `xclock` or `xeyes` from the
Big Terminal. The first connection starts Xwayland. Each managed X window
has its own taskbar entry and participates in the usual desktop shortcuts,
workspaces, tiling and overview.

These programs are native Tunix executables linked with Xlib or XCB.
Xwayland implements the X11 display protocol. It does not load binaries
from another OS.

## Choosing a session

| Command from a foreground console login | Result |
| --- | --- |
| `startwayland` | TVVT with the configured panel, Wayland and on-demand X11 |
| `startwayland --gpu` | The same window types, with accelerated composition on a capable provider |
| `startwayland --desktop --no-xwayland` | TVVT without an X display or panel. Add `--panel /usr/bin/tvvt-shell` for Quickshell. |
| `startwayland --terminal-only` | The smaller `twc` session with a single terminal |

## Rendering

The default `make -j32 demo` supports X11 with software rendering.
For acceleration, [enable VirGL in the QEMU build](graphics-render-plan.md#virgl-qualification)
and start the guest with `make -j32 demo QEMU_VIRGL=1`.

Run `glxinfo -B` and check **OpenGL renderer string**. Both GPU and
software Mesa contexts can report **direct rendering: Yes**. Run
`glxgears` for a visible GLX test. Both commands come from `mesa-utils`
in the demo image.

| Path | How a frame reaches TVVT |
| --- | --- |
| X11 drawing | Glamor uses EGL when the compositor and server agree on an accelerated provider and image layout. A completed snapshot can outlive the writable backing pixmap. |
| GLX or EGL on X11 | Mesa renders in the client. DRI3 carries an immutable snapshot to Xwayland. Present can forward it directly to TVVT for an eligible whole-window flip. |
| Software client | Mesa softpipe uploads pixels through MIT-SHM when available, with ordinary X image upload as a fallback. Try `LIBGL_ALWAYS_SOFTWARE=1 glxinfo -B` to check the local path. |
| Software desktop | Xwayland draws into Wayland shared memory. GLX and EGL-X11 clients can still use softpipe. |

To isolate transport issues, `LIBGL_DRI3_DISABLE=1` selects software
presentation for a client. To run the whole X server without Glamor on an
accelerated desktop, launch a fresh session from the console with
`XWAYLAND_NO_GLAMOR=1 startwayland --gpu`.

The GL version, extensions and maximum dimensions depend on the active
[render provider](render-contract.md). Use the X11 EGL platform with an Xlib
display or call `eglGetDisplay` with that display. The default EGL display
remains surfaceless. An X display does not grant modesetting authority.

## X11 scaling

In [Display settings](tvvt-controls.md#displays-and-scaling), choose how
TVVT handles legacy X windows. Both choices keep native Wayland clients on
their own per-output scales.

| Policy | X desktop | Best fit |
| --- | --- | --- |
| Scaled by TVVT (default) | One X pixel per logical pixel. The compositor samples the window at each destination's scale. | Older apps and mixed-density monitors. Enlargement can soften text. |
| Applications scale themselves | One X grid at the primary's scale when Xwayland starts. TVVT supplies Xft DPI and cursor size hints. | DPI-aware clients can draw at native resolution on the primary. Apps that ignore DPI can look small. Other monitors may still require resampling. |

Xwayland starts on demand. A running server keeps its grid so existing
windows, menus, pointer coordinates and grabs stay consistent. A changed
policy takes effect at the next server start. Signing out and back in
guarantees a new server.

## Inspecting a running desktop

| Command | What to look for |
| --- | --- |
| `echo "$DISPLAY"` | A local display number assigned to this session. Do not assume `:0`. |
| `xauth info` | The session's private authority file and entry count |
| `xdpyinfo` | Server information, visuals and available X extensions |
| `xrandr --query` | Logical outputs advertised to X clients. Configure physical monitors through [TVVT](tvvt-controls.md). |
| `xprop -root _NET_WORKAREA _NET_CLIENT_LIST` | The X root's usable bounds and managed windows |
| `xev -event keyboard` | Keys delivered to the focused X test window |
| `glxinfo -B` | Active renderer, supported OpenGL profiles and versions |
| `glxgears -swapinterval 0` | Unpaced rendering when the presentation path supports it |
| `x11perf -repeat 1 -reps 128 -putimage100 -shmput100` | Conventional image uploads and shared-memory uploads |

When a program cannot open its display, check `DISPLAY` and `XAUTHORITY`
inside the graphical login. Run the client as the logged-in user. A login
on another VT or an SSH shell has its own environment.

On an older installation, check `ls -ld /tmp/.X11-unix` before starting
the first graphical login. If it is missing, run
`mkdir -m 1777 /tmp/.X11-unix` as root. Fresh images create this shared
socket directory automatically.

## Session ownership and recovery

* **At login**, `tvvt-wc` reserves a free X display and local sockets in
  `/tmp/.X11-unix`. It writes a random MIT-MAGIC-COOKIE-1 entry
  under the account's private `XDG_RUNTIME_DIR`. It shares the display number
  and file path with its applications and the login's D-Bus activation service.
* **On first use**, wlroots passes the listeners, a private Wayland connection
  and a window-manager connection to Xwayland. Only that Wayland client can
  bind the Xwayland pairing protocol. Ordinary clients cannot bind the
  compositor's private shell interface. The server has no TCP listener.
* **When the last X client disconnects**, the server exits after a ten-second
  grace period. The compositor keeps the listeners and cookie. If the server
  crashes, existing X clients lose their connections. The next connection
  can start a fresh server. Wayland clients stay connected.
* **At logout**, TVVT withdraws the display and removes the authority file.
  The session launcher also removes leftover cookies after a compositor crash.

The compositor holds an exclusive lock on `/tmp/.X<number>-lock` for the
lifetime of the display. Its PID alone cannot identify a live reservation
after reboot. A later login can reclaim its own abandoned sockets after
locking the same file and checking both local bindings. The check does
not open an X connection or launch another session's server.

**One X display is a shared trust domain.** Authorized X clients can interact
with each other through X11. Keep the cookie private. Use separate logins
when clients should not share an X display.

## Window manager and data transfers

| Boundary | Behavior |
| --- | --- |
| Windows | TVVT associates an X window with its current Wayland surface. Withdrawal ends that association. A later map can pair the same X ID with a new surface. |
| Placement | Normal windows use the desktop's decorations and layout. The X adapter translates root coordinates, size increments, transient parents and state changes. Override-redirect menus follow their owner without a separate task. |
| Focus | ICCCM No Input windows leave the keyboard with the current client. A background X activation request cannot take focus from a native application or switch workspaces. |
| Outputs | RandR follows TVVT's primary and each independent output. Adjacent screens share a rounded edge on the X grid. The X root is limited by RandR's 32767-pixel axes. `_NET_WORKAREA` gives a bounding rectangle. TVVT places windows using each output's own usable area. |
| Clipboard | X access to the regular clipboard and the mouse selection (`PRIMARY`) requires X keyboard focus. They have separate owners. Large X selections use INCR handshakes with nonblocking writes to the receiver. |
| Drag and drop | X and Wayland clients exchange XDND offers. For X-to-Wayland copies TVVT validates a real seat grab and hit-tests the native destination. The bridge offers copy only in this direction. |
| Transport | Eligible streams use [direct Unix I/O](unix-direct.md). Ancillary descriptors retain kernel ordering. MIT-SHM supports both descriptor-backed and System V segments. The client must wait for server consumption before reusing pixels. |

## Graphics objects and lifetime

Tunix implements the X11 requests over local sockets. Its DRI3 descriptors
use a Tunix contract. Clients expecting Linux DRM ioctls or dma-bufs need
a native loader. The server provides GLX configuration discovery and direct
contexts. It does not execute indirect GLX command streams.

| Operation | Contract |
| --- | --- |
| Discover | The Wayland buffer manager identifies the compositor's provider and layouts. DRI3 Open returns a sealed description with no live context. Deferred acquire also requires the bridge's explicit `TU_RENDER_BRIDGE_ACQUIRE` flag. |
| Import | DRI3 1.2 accepts single-plane, 32-bit color snapshots for depth 24 or 32. The server checks geometry, provider, layout, stride, offset and modifier against the image descriptor. Legacy requests must also match the allocation size. |
| Draw or read | The first X access resolves the snapshot into a private writable pixmap. Glamor can reuse untouched reservations of matching geometry and depth while imports overlap. It never pools a resolved pixmap. |
| Present | A full flip can skip that resolve. Each Wayland attachment retires independently. A Present completion paces the client. Deleting an XID or closing the producer cannot recycle storage still in use. |
| Synchronize | X Sync shared fences use a size-sealed memory file and a process-shared futex. The render provider independently enforces image completion and access rights. |

The bridge intersects both endpoints' layout masks with formats it can
validate. Mesa requires `TU_RENDER_BRIDGE_COLOR` for additional packed private
colors. An older bridge that forwarded unfamiliar mask bits retains its
original BGRA behavior.

The client keeps its own draw target. Export can involve a GPU copy even
when Xwayland forwards the frame without sampling it. Each window consumes
its own Present events. Interval 1 requests paced presentation. Interval
0 permits overlap if the server supports asynchronous presentation.

When the client needs to wait, Mesa checks outstanding X requests starting
with the newest. This catches a rejected Present that will never generate
a completion event. After a lost connection, reopen the display and
recreate the affected graphics objects.

## Building and testing

The `tunix-desktop` package pulls in Xwayland, `xkbcomp`, keyboard data and
bitmap fonts. The demo also includes the development headers. On smaller
installations, select the packages used by your client.

| Interface | Development package | `pkg-config` name |
| --- | --- | --- |
| Xlib | `libx11-dev` | `x11` |
| XCB | `libxcb1-dev` | `xcb` |
| Share an Xlib connection with XCB | `libx11-xcb-dev` | `x11-xcb` |
| MIT-SHM | `libxcb-shm0-dev` | `xcb-shm` |
| GLX | `mesa-dev` | `glx` |
| EGL on X11 | `mesa-dev`, `libx11-dev` | `egl`, `x11`, and `gl` or `glesv2` |
| DRI3 and Present | `libxcb-present0-dev` and its dependencies | `xcb-dri3`, `xcb-present` |
| Shared X Sync fences | `libxshmfence-dev` | `xshmfence` |
| Read the active server keymap | `libxkbcommon-x11-dev` | `xkbcommon-x11` |

For example, link a shared image client with
`cc -o viewer viewer.c $(pkg-config --cflags --libs xcb xcb-shm)`.
See [host build requirements](ports.md#wayland-packages) for cross builds.

Run one VM target at a time. `test-xwayland` checks a standalone root window
and the rootless window manager inside a second compositor. It exercises
live and stale reservations, a failed launch, server replacement, idle exit
and a Wayland-only session.
It compares the same pixel data and destination with and without MIT-SHM.
Timing ends at an X reply following the batch, before any guarantee of scanout.
For clipboard measurements it streams 4 MiB from X11 to Wayland. The timer
starts with the Wayland receive request and stops at EOF. Separate transfers
test a stalled reader and cancellation.

`test-xwayland-desktop` exercises a graphical login and Quickshell. The GLX
and EGL-X11 clients first use an OpenGL core profile with an offscreen
pixel buffer. They check readback before and after `glFinish`, destroy the
buffer and create a window. After resizing it, they compare X readback with
the visible output. On an EGL desktop the test also checks the snapshot
contract, a cross-process fence, forced software clients and replacement of
the X server during a live GLX application.

```sh
make -j32 test-xwayland IOMMU_TEST_VENDOR=amd
make -j32 test-xwayland-desktop TVVT_NATIVE_RENDERER=pixman IOMMU_TEST_VENDOR=amd
make -j32 test-xwayland-desktop TVVT_NATIVE_RENDERER=egl IOMMU_TEST_VENDOR=intel
make -j32 benchmark-xwayland IOMMU_TEST_VENDOR=intel
```

### Reading the benchmark

Look in `build/xwayland-egl/egl-quickshell-results/` for the guest report
and host CPU placements.

| Result | Interpretation |
| --- | --- |
| `xwayland.json` | XCB round trips, window creation and destruction, image uploads, Wayland protocol latency, EGL swaps and glmark2 submission rates. |
| `xwayland-benchmark.log` | Raw guest output including the actual renderer and measured frame counts. |
| `xwayland-keys.json` | Key injection to the first matching RFB pixel in the same guest. The test compares X11 pixmap copies with Wayland shared-memory commits. Both clients show 96×64 pre-painted patches. |
| `x11-keys.jsonl`, `wayland-keys.jsonl` | Individual observations after a full warmup color cycle. The first record measures forced refreshes separately. RFB timing includes composition and the host frontend. |

Each glmark2 process runs `build`, `texture`, `desktop`, `buffer` and
`terrain` in one context. Keep this order to expose costs when switching
from textures to streamed vertex updates. Compare the two GLES2 clients at
the same size. Submitted frames can outnumber visible refreshes.

The `wayland` section separates protocol costs from drawing. The first
three probes use 128 warmups and 4096 timed transactions each. Compare
the wall-clock distribution with calling-thread CPU time per transaction.

| Measurement | Work included |
| --- | --- |
| `sync` | Empty Wayland round trip. |
| `commit` | Commit and flush a roleless surface before the sync. |
| `descriptor` | Create and destroy a one-page SHM pool with descriptor transfer before the sync. |
| `swaps` | A moving GLES rectangle on a 640×480 surface, swap interval zero, without the application's per-frame round trip in glmark2. Reports submitted frames and total elapsed and thread CPU nanoseconds. |
| `concurrent_swaps` | Two independent clients repeat the swap test at once. The combined rate uses the first start through the last finish. Inspect the overlap and both individual rates to spot serialization or starvation. |
| `swap_scaling` | The same workload at 1, 2, 4 and 8 clients. Check the common overlap, per-client rates and Jain's fairness index (1 means equal rates). A high combined rate alone can hide starvation. |
| `translucent_scaling` | Repeat with half-alpha backgrounds. Overlapping windows require blending where opaque windows can hide the content beneath them. |
| `slots` | Optional TVVT session totals for [persistent presentation](render-contract.md#persistent-presentation-slots). Compare registrations (descriptor transfers), attachments (uses) and acquisitions (immutable images actually needed). Other clients in the session also contribute. |

For a longer contention check, launch several copies of
`wayland-swaps --seconds 15` in the same session. Add `--translucent`
to exercise blending. The default is two seconds after warm-up. The
client reports the timed interval before testing two resizes. Use only
complete runs and check that the clients overlapped.

For diagnostic builds, `SCHED_WAKE_PROFILE=1` adds client-thread IPC counters
to the raw report, including the sampling calls. `PERF_TESTS=1` also reports
wake-to-dispatch time. Compare production throughput with profiling off.

To repeat the throughput workload on another X11 and Wayland desktop,
build `x11-roundtrip` and `wayland-roundtrip` in `tests/xwayland-render`
and `wayland-swaps` in `tests/wayland`. Use `PKG_CONFIG=pkg-config` and
put the resulting commands on `PATH`.
Run `glxinfo -B` and `sh tests/xwayland-render/bench.sh` with both displays
available. Use the same glmark2 release, flavors and frame-count reporting
patch as the [Tunix port](ports.md). For separate key delivery and frame
pacing measurements, see the [TVVT benchmarks](tvvt-validation.md).

### Linux comparison guest

Start with the matching kernel, initrd and extracted Weston packages from
the [Wayland Linux reference](graphics-render-plan.md#wayland-key-latency).
The overlay builder needs the distro's Xwayland, XKB tools, X11 bitmap fonts, `glxinfo`,
`x11perf` and build dependencies for the GLX, EGL, GLES and Wayland
glmark2 clients. Give it the archive pinned by `ports/glmark2/package.json`.
It verifies the digest before building the Linux clients.

```sh
tools/xwayland_linux_initrd.sh "$LINUX_INITRD" "$WESTON_SDK" "$GLMARK2_ARCHIVE" build/x11-linux
make -j32 build/tests/mesa-affinity-guard.so
TUNIX_TEST_MESA_AFFINITY_GUARD="$PWD/build/tests/mesa-affinity-guard.so" \
  python3 tools/wayland_linux_latency.py "$KERNEL_IMAGE" build/x11-linux/initrd.zst \
    build/x11-linux/results --xwayland --match-topology --vendor intel \
    --uefi "$OVMF_CODE" "$OVMF_VARS"
```

Match the virtual IOMMU, host CPU placement and render aperture on both
runs. Use `--pins` and `--helpers` for different host topologies. The Linux
guest uses Weston's desktop shell. Both guests run the same five scenes,
XCB and upload workloads, keyboard clients and pixel observer. Differences
can include the compositor, Mesa, Xwayland and the guest device stack.
