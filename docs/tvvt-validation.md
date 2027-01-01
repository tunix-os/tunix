# TVVT validation and performance {#tvvt_validation}

## Desktop and panel tests

Run one VM at a time. The native tests boot the Tunix guest and use the
guest’s display driver. Nested tests run a second Wayland server inside
`twc`. Both test environments use virtual hardware. Physical multi-monitor
timing and power management still need separate qualification.

On the 9950X use `make -j32` with one target below. Set
`IOMMU_TEST_VENDOR=amd` or `intel`. For native desktop fixtures test
`TVVT_NATIVE_RENDERER=pixman` and `egl`. Give each run a fresh
`TVVT_NATIVE_RESULTS` directory to retain its serial log and login report.

| Target | What it verifies |
| --- | --- |
| `test-qt6` | Threading and deadlines, process and local IPC, network and TLS, QV4 with CET, QWidget input, QML AOT, glyph coverage and frame changes. |
| `test-supertuxkart` | [SuperTuxKart 1.5](ports.md#supertuxkart-15) on native SDL Wayland and EGL. Checks race rendering, keyboard pause/resume, audio frame progress, a timed three-kart run and clean exit. Requires VirGL. |
| `test-quickshell` | Private panel and public clients, keyboard-authorized UTF-8 clipboard transfer, workspace retirement and activation, native models, IPC, startup recovery and logout. |
| `test-xwayland` | Rootful and rootless [X11](xwayland.md), authorization, XKB, input, clipboard and PRIMARY, drag and drop, window geometry, RandR, shared images, client tools and server recovery. |
| `test-xwayland-desktop` | D-Bus activation, Xterm input, lock and task controls, GLX and EGL-X11. The EGL run also checks Glamor, DRI3, Present, X Sync and server restart under load. |
| `benchmark-xwayland` | Pinned XCB latency, child-window throughput, ordinary and shared uploads, [matched X11 and Wayland scenes](xwayland.md) and visible key response. |
| `test-tvvt-desktop` | Nested compositor, panel permissions, layers, popups, activation, three-window cycling, dynamic workspaces, rows and columns, mixed scales, presentation, splits, zones, pointer constraints, shortcuts, clipboard, drag and drop, a 96 KiB paste against a stalled PTY reader and loss of all outputs. |
| `test-tvvt-upgrade` | Install the current packages over the three old packages. Check the account settings, aliases and package owners. Then run the nested test. |
| `test-wayland-login` and `test-wayland-greeter` | Physical foreground handoff in the VM, first administrator setup, rejected password, terminal-only mode, repeated full-page scrollback with Shift released between steps, logout and recovery. Add `TVVT_TEST_APPS=1` to the greeter for Vim and htop. |
| `test-account-tvvt` | [Account switching](account-exec.md) from the Big Terminal, using the regular zsh, Quickshell and a nested PTY. Checks root's working directory, removal of desktop environment variables and return to the invoking account. |
| `test-settings-tvvt` | Create and edit a local administrator, read man and Info manuals, then launch Date & Time from the terminal and launcher. Authenticate, change the clock, zone, format and SNTP, then check revocation on lock. Verify terminal and panel fonts, shared colors in open and newly started Qt and GTK apps, and Qt switch indicators. Use `TVVT_NATIVE_LOGIN=demo` for root unlock and a live SNTP server change. |
| `test-file-manager` / `benchmark-file-manager` | [Files](file-manager.md) on a logged-in desktop, removable media and folder model workloads. |
| `test-launcher` / `benchmark-launcher` | [Search and launch](launcher.md) across two outputs, panel recovery, lock and latency with a large catalog. |
| `test-tvvt-layout` | Host Qt 6.11 Core and Qml, Wayland headers and scanner. Exercise monitor drag and snapping, panel layout, undo, recovery, file replacement and widget discovery. Set `TVVT_HOST_QT` to the host Qt prefix if needed. |
| `test-tvvt-editor` | Run the graphical editor with real keyboard and pointer input. Verify live changes, persistence, auto-hide, overlap, QML reload and recovery. Reject bad syntax and bindings before applying and restoring a clock face. Add `TVVT_EXTENDED=1 TVVT_HOTPLUG=1` to move a panel across displays and unplug the destination. |
| `test-tvvt-native` | Authenticated desktop, window and overview, VT switching, lock, static idle, launcher and compositor crash. Quickshell is the default. This exercises task controls, panel restart, live TVVT Settings updates, icon and pointer selection, shortcut recording for both scopes, saved values and PTY resize. |
| `test-tvvt-hotplug` | Independent keyboard focus on both terminals via USB mouse, panel on two outputs, visible client area after a window move, a third output appearing after login, resizes, loss of every output, reconnection and protected hotplug. |
| `test-tvvt-monitors` | Host checks for layout connectivity, coordinate overflow, X11 rounding, reordering, ambiguous identities and malformed preferences. |
| `test-tvvt-display` | [Display settings and recovery](#display-settings-and-recovery) on two native outputs with Quickshell. |
| `test-tvvt-guard TVVT_EXTENDED=1` | Automatic lock, inhibitors, blank/wake, VT attempts, wrong and correct passwords. Terminate the locker, compositor, display policy, account provider and GPU driver in separate trials. |
| `test-tvvt-capture` | Consent, single-frame and stream semantics, buffer offsets and padding, slow consumers, lock and disconnect revocation, rotated output and decoded PNGs. |
| `test-tvvt-capture TVVT_NATIVE_PANEL=quickshell` | Revoke a stalled client's stream through **Sharing** on the dashboard. The compositor retains the consent prompt and the panel receives no frames. |
| `test-display-portability` and `test-display-handoff` | Host-side inventory, layout, provider and ownership checks. |

For the upgrade test, save pre-WC archives as `tunix-compositor.tpkg`,
`tunix-desktop.tpkg` and `libwlroots-0.20.tpkg` under a directory supplied
as `TVVT_UPGRADE_FROM`. The fixture builds a disposable ext4 root with the
old ownership records, then runs `tpkg add --replace` in the guest.

The two Qt tests select the renderer with `QT6_RENDERER=egl` or
`QT6_RENDERER=pixman`. The desktop tests use `TVVT_NATIVE_RENDERER`.
Use `IOMMU_TEST_VENDOR=amd` and `intel` on separate runs.
`test-tvvt-hotplug` defaults to Quickshell. This test and
`test-tvvt-native TVVT_NATIVE_PANEL=quickshell` check the
three layouts, account preferences, 125% scale, a quarter turn, live accent
changes, task controls and panel replacement. Their output directory includes
a screenshot of each layout and the dashboard.

On `test-tvvt-native` and `test-tvvt-hotplug`, add `TVVT_TEST_APPS=1` to
exercise htop transitions and buffer reuse. `TVVT_EXTENDED=1` requests two
scanouts. The fixture deliberately holds back one output by 80 ms while
checking that its peer can submit frames. A live clock and cursor still
cause updates. The static check runs without either client.

## Display settings and recovery

Run `make -j32 test-tvvt-display TVVT_NATIVE_RENDERER=egl`, then repeat
with `TVVT_NATIVE_RENDERER=pixman`. Use separate `TVVT_NATIVE_RESULTS`
directories. The fixture sends USB input to Settings and observes the
presented images, including the second monitor.

| Scenario | What to verify |
| --- | --- |
| Client permissions | A background request, a stale serial, an incomplete draft and an unknown head all fail before a prompt. |
| Display modes | All six scales, drag placement, an EDID size, custom 4K at 200%, rotation, mirroring and disabling a display. |
| Recovery | Revert by mouse, Escape, timeout, VT switch, unplug and client exit. Remove the primary while the only remaining screen is mirrored or disabled. |
| Session | Keep a confirmed mode through a second login and lock. Pause the compositor during preview and check that the display service independently restores the console. |
| X11 | Check both coordinate grids and DPI hints. Move a running X client between densities, verify its visible area and click position, then change policy without disconnecting it. |

## Measuring the panel

Run `make -j32 benchmark-tvvt-shell` with the [VirGL prerequisites](graphics-render-plan.md).
It measures Quickshell in three sequential guests for EGL, software
rendering and keyboard delivery. Each uses the same CPU placement, output
mode and two loads. Set `SHELL_RESULTS` to a fresh prefix for each series.

| Measurement | How to read it |
| --- | --- |
| First map | From the supervisor's launch attempt to the first mapped layer. Includes fork, exec and dynamic loading. Two intermediate timestamps mark the first offer of layer shell to the panel and creation of its first layer. |
| Idle | Wait one second after map, then measure CPU time, layer commits and resident memory. CPU is a percentage of one logical CPU. Both RSS samples include shared pages. |
| Keyboard delivery | Guest keyboard IRQ entry to Wayland application callback. No draw, swap or scanout is included. |
| Visible feedback | Host injection through the first visible change in the GUI and terminal, separately for software and OpenGL. |
| Taskbar | Button press to visible minimize or restore through the panel. Includes the nominal 5 ms click and frontend refresh time. Check actual hold durations in `task-hold-*`. |
| Swap pacing | VirGL, a fixed client area of two thirds of each screen dimension and then fullscreen. The client checks its framebuffer size throughout the run. |

The default four-second idle sample includes CPU and memory
updates. Set `SHELL_IDLE_SECONDS=70` to cover the network and storage
refreshes and at least one change of minute. The report rejects mixed
intervals, panels and incomplete windows.

The taskbar test runs after GUI typing, before the client and its load
workers exit. It keeps one RFB connection open and watches a spot inside
the client. Eight warmup cycles precede `SHELL_SAMPLES` measured cycles.
Each pair must show the underlying terminal, then exactly the same client
color as before. A timeout or a missing event invalidates the run.

To pool measurements from `SHELL_RESULTS=build/a` and `SHELL_RESULTS=build/b`,
pass both output prefixes to the reporter. It computes percentiles from
the original events.

```sh
python3 tools/tvvt_wc_report.py --pixman --panel quickshell build/a-quickshell build/b-quickshell
```

For a longer input trace on the same desktop, leave out the visible change
and animation cases. The following run records the compositor forwarding
time and counts keypresses that took more than a millisecond to deliver.
The panel benchmark writes the client and compositor records to its
disposable ext2 root. After the VM stops, the harness reads them with
`debugfs` and keeps `w9-keys.log` and `w9-compositor.log` beside the timing
data. This avoids sending thousands of lines through the boot console.

```sh
make -j32 benchmark-tvvt-shell SHELL_KEYS_ONLY=1 SHELL_KEYS=2048 \
    TVVT_W9_TRACE=1 SHELL_RESULTS=build/key-panel
python3 tools/tvvt_wc_report.py --keys-only --panel quickshell build/key-panel-quickshell
```

## WC performance measurements

`benchmark-tvvt-wc` runs four guests in sequence. `WC_RESULTS` gives each
series a common output prefix.

| Suffix | Measurement |
| --- | --- |
| `-egl` | Key to RFB-visible change with 160 key presses per case, then 120 animation frames per window geometry |
| `-pixman-latency` | Same key and load sequence using software rendering |
| `-pixman` | Live Quickshell session, recovery and idle presentation count |
| `-keys` | Keyboard IRQ entry to the Wayland client's callback with 512 presses per load |

Use a different prefix per run to retain both the samples and their CPU
affinity reports. To compare several complete runs, use this command with
your prefixes.

```sh
python3 tools/tvvt_wc_report.py --pixman build/wc/new1 build/wc/new2 --before build/wc/old1 build/wc/old2
```

Omit `--pixman` to use older runs that lack software latency measurements.
The report compares the VM configuration and guest wait backend, checks QEMU
thread placement at the start and end of each case, matches post-warmup
presses to the guest trace and checks key order, pacing, pointer activity
and the sequence of visible updates. For the EGL animation it checks
the geometry, refresh information and sample count of each window mode.
It pools individual observations. Compare the background
workers' throughput alongside the latency percentiles. Keep the host, guest
topology, hardware wait profile, key pattern and display geometry identical.

`benchmark-tvvt-scanout` repeats the same 120-swap VirGL workload with
composition forced and then with fullscreen bypass allowed. Inspect
`output_frames` in each login report. `direct` counts accepted client
buffers, `staged` counts Pixman pixels copied into display targets and
`exported` counts pixels sent through the EGL compositor export. These
counts exclude device-internal transfers.

## Desktop interactivity benchmark

`make -j32 benchmark-tvvt-interactive IOMMU_TEST_VENDOR=amd` starts the
Pixman desktop with Quickshell and the TVVT background after a real VT login.
Add `TVVT_NATIVE_RENDERER=egl` for VirGL. The
fixture runs four cases in one session. Each case warms up for 64 key presses
and records 300 matched color changes by default.

| Case | Work between key press and pixels |
| --- | --- |
| GUI idle | A Wayland SHM window attaches its next prepainted buffer. |
| Terminal idle | A PTY application changes a row segment with an RGB escape sequence. TVVT parses, paints, and commits it. |
| GUI and terminal loaded | Repeat each case with two runnable compute processes in the two-vCPU guest. |

The Ryzen reference uses one host LLC for the vCPUs and the other for QEMU
render helpers. Tunix schedules its own threads normally. Run comparisons
sequentially with the same QEMU and host load. Set `TVVT_INTERACTIVE_SAMPLES`
to change the sample count and `TVVT_NATIVE_RESULTS` to keep each run in a
separate directory. The default output is
`build/tvvt-native/pixman-interactive-results` or `egl-interactive-results`.
Each case retains its raw input-to-RFB-pixel observations, forced-refresh
control, and verified thread placement. The VirGL guest report also records bytes
copied on successful partial SHM uploads and the bytes that full snapshots
would have copied for those same updates.

For a HiDPI comparison, repeat the GUI and terminal replay with
`TVVT_W9_SCALE=125` or `TVVT_W9_SCALE=200` on the same physical scanout.
Use a separate results directory for each scale. The fixture changes the
scale through the normal compositor shortcut before warmup, verifies the
rendered panel height and writes `output-scale.json` for scaled runs.
Set `TVVT_W9_SIZE=3840x2160 TVVT_W9_SCALE=200` to compare 4K with 1080p
at the same logical desktop size. The test checks the physical scanout too.
Fixed-coordinate application replays require the original 100% layout.

The [W9 benchmark](graphics-render-plan.md#wayland-w9) adds storage and GPU
load, joined guest timings and EGL frame pacing. The
[keyboard delivery benchmark](graphics-render-plan.md#wayland-key-latency)
keeps the window static and times guest IRQ entry to the client callback.

For rendering contention, use `TVVT_NATIVE_RENDERER=egl` and
`TVVT_W9_LOADS="idle render"` with `benchmark-tvvt-interactive`. The
`render` load runs one independent EGL client per guest CPU with swap
interval zero. Check their frame counts alongside the GUI and terminal
percentiles. A faster input response at the expense of starving the
renderers is a different result from reducing the cost of each swap.
Use the [throughput tests](xwayland.md) for per-client fairness and
blended windows.

Both profiles use QEMU's EGL headless display listener with RFB capture to
keep the host refresh cadence fixed. The listener also works with the guest's
software renderer and avoids RFB's adaptive idle polling. The RFB frontend
typically took about 30 ms for a forced refresh here.
It uses a different update path for damage, so treat that interval as a
control and report the observed percentiles directly. The benchmark covers a
localized redraw and CPU contention. Application startup, continuous
animation, and physical input-to-photon time need separate measurements.

The native compositor tracks submission and completion separately for
each monitor. VirGL and Pixman snapshot only the damaged
rectangles for partial XRGB8888 and ARGB8888 updates. They stage every
rectangle before publishing the complete texture update. Pixman retains one
private texture per such surface and reads it directly when repainting an
unchanged surface. Initial texture creation and generic data-pointer access
still take full snapshots.
