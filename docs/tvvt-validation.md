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
| `test-quickshell` | Private panel and public clients, keyboard-authorized UTF-8 clipboard transfer, workspace retirement and activation, native models, IPC, startup recovery and logout. |
| `test-tvvt-desktop` | Nested compositor, panel permissions, layers, popups, activation, three-window cycling, dynamic workspaces, rows and columns, mixed scales, presentation, splits, zones, pointer constraints, shortcuts, clipboard, drag and drop, a 96 KiB paste against a stalled PTY reader and loss of all outputs. |
| `test-tvvt-upgrade` | Install the current packages over the three old packages. Check the account settings, aliases and package owners. Then run the nested test. |
| `test-wayland-login` and `test-wayland-greeter` | Physical foreground handoff in the VM, first administrator setup, rejected password, terminal-only mode, repeated full-page scrollback with Shift released between steps, logout and recovery. Add `TVVT_TEST_APPS=1` to the greeter for Vim and htop. |
| `test-account-tvvt` | [Account switching](account-exec.md) from the Big Terminal, using the regular zsh, Quickshell and a nested PTY. Checks root's working directory, removal of desktop environment variables and return to the invoking account. |
| `test-settings-tvvt` | Create and edit a local administrator, read man and Info manuals, then launch Date & Time from the terminal and launcher. Authenticate, change the clock, zone, format and SNTP, then check revocation on lock. Verify fonts in the panel, terminal settings and both open and newly started Qt and GTK apps. Use `TVVT_NATIVE_LOGIN=demo` for root unlock and a live SNTP server change. |
| `test-file-manager` / `benchmark-file-manager` | [Files](file-manager.md) on a logged-in desktop, removable media and folder model workloads. |
| `test-launcher` / `benchmark-launcher` | [Search and launch](launcher.md) across two outputs, panel recovery, lock and latency with a large catalog. |
| `test-tvvt-native` | Authenticated desktop, window and overview, VT switching, lock, static idle, launcher and compositor crash. Quickshell is the default. This exercises task controls, panel restart, live TVVT Settings updates, icon and pointer selection, shortcut recording for both scopes, saved values and PTY resize. |
| `test-tvvt-hotplug` | Independent keyboard focus on both terminals via USB mouse, panel on two outputs, visible client area after a window move, a third output appearing after login, resizes, loss of every output, reconnection and protected hotplug. |
| `test-tvvt-guard TVVT_EXTENDED=1` | Automatic lock, inhibitors, blank/wake, VT attempts, wrong and correct passwords. Terminate the locker, compositor, display policy, account provider and GPU driver in separate trials. |
| `test-tvvt-capture` | Consent, single-frame and stream semantics, buffer offsets and padding, slow consumers, lock and disconnect revocation, rotated output and decoded PNGs. |
| `test-tvvt-capture TVVT_NATIVE_PANEL=quickshell` | Revoke a stalled client's stream through **Sharing** on the dashboard. The compositor retains the consent prompt and the panel receives no frames. |
| `test-display-portability` and `test-display-handoff` | Host-side inventory, layout, provider and ownership checks. |

For the upgrade test, save pre-WC archives as `tunix-compositor.tpkg`,
`tunix-desktop.tpkg` and `libwlroots-0.20.tpkg` under a directory supplied
as `TVVT_UPGRADE_FROM`. The fixture builds a disposable ext2 root with the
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

### Multi-output and recovery results

On the Ryzen KVM host the AMD-Vi/Pixman and VT-d/VirGL runs both survived
the loss of all viewers, partial password entry during hotplug, a panel
restart, and separate forced exits of `tvvt-wc`, `tunix-greeter`,
`display-srv`, `user-srv` and `virtio-gpu-drv` while locked. The capture
runs decoded 1920×1080, 93×45 and rotated 1080×1920 PNGs and required new
consent on replug.

| QEMU test | Pixman | VirGL |
| --- | ---: | ---: |
| Second monitor's submissions with the injected delay | 118 | 200 |
| Primary frames submitted during those waits | 275 | 373 |
| Static scene, no clients, presents in one second | 0 | 0 |
| Live Waybar session during hotplug checks, presents in one idle second | 6 | 5 |

The two rendering tests exercise different client sequences. The overlap
counts verify that one monitor makes progress while another is busy.
On the primary output, Pixman staged 130.71 million pixels across 1,243
presentations. Copying the full output each time would have staged 2.58
billion pixels. The EGL path drew only the damaged regions but still exported
an immutable image on each composed frame. Fourteen fullscreen client frames
went straight to the presenter in that run.

Both static tests launched a terminal through **Super+Space** and recovered
the text VT after a forced compositor exit.

### Qt and Quickshell qualification

Before boot, both fixtures check the staged executables, libraries and
plugins for shadow stacks, segment permissions, eager binding and the
native thread, network and JIT imports. To repeat that check on an
existing demo build, run
`python3 tests/qt6_elf_test.py build/demo/ports-root quickshell`.

The Qt 6.11.3 fixtures ran in 8 GiB KVM guests with two virtual CPUs on a
Ryzen 9950X. Both guests reported qualified MWAITX. The OpenGL guest used
VirGL with a host Intel Arc A380. The table reports individual runs. The
CPU timings show the scale of each operation, including guest scheduling.

| Measurement | AMD-Vi, software | VT-d, OpenGL |
| --- | ---: | ---: |
| Construct QApplication | 21.05 ms | 21.96 ms |
| Qt Quick Controls AOT first frame | 89.63 ms | 127.01 ms |
| QV4 interpreter, 128 × 10,000 iterations | 8.65 ms | 8.54 ms |
| Same function after JIT compilation | 2.14 ms | 2.19 ms |
| Seal one page, average of 256 allocations | 1.21 µs | 1.20 µs |

The JavaScript test checks the compiled entry pointer as well as the answer.
It exercises a signal during a callback, an exception, four independent
compiler threads and a policy change after engine construction. The HTTPS
test creates a temporary loopback certificate, uses it as the client trust
anchor and requires a verified response.

An earlier paired startup check on the same AMD-Vi/VirGL guest traced most
of the delay to symbol resolution during Wayland plugin loading. Replacing
the runtime loader's linear symbol scans with the [SysV hash lookup](runtime-loader.md#interpreter-search-and-symbol-publication)
reduced construction of QApplication from 7.73 s to 31.6 ms. This interval
starts inside `main`. It excludes process launch and the time to draw a window.

The Quickshell fixture used the opposite IOMMU assignments. A keypress
authorized a selection in a public client and a separate client read the
multilingual text. Neither received private desktop controls. On Pixman,
the first panel deliberately quit before mapping. Its replacement had to
receive the recovery hint and complete all checks before logout.

The complete Quickshell desktop also passed the AMD-Vi/Pixman and VT-d/VirGL
extended hotplug runs. Each session exercised all three layouts, preference
persistence, fractional scale, rotation, a third display, removal of all
outputs, protected unlock and exit to the VT after compositor loss.

| Dashboard action | What the fixture checks |
| --- | --- |
| Click **Run** or **Sharing** | Run opens search. Sharing opens the compositor prompt. Escape returns to the terminal. |
| Type `x` into the menu and press Escape | The terminal receives neither character. The first command typed after dismissal switches layouts without refocusing the terminal. |
| Kill the panel with a menu open in Vector | The replacement uses Vector. A terminal command switches to Orbit without a mouse click. |

The capture fixture exercised **Sharing** with a live stream on AMD-Vi/VirGL
and VT-d/Pixman. The client stopped requesting frames. Opening the dashboard,
reviewing the stream and revoking it still worked. The fixture then verified
revocation on output removal, rotation and lock.

The fixture's `taskbar_observed_ms` includes mouse injection and screen
capture. EGL capture starts a separate VNC client. For repeatable timings
use the persistent connection in the panel benchmark below.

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

### Q9 desktop results

The final default-panel run used `make -j32 benchmark-tvvt-shell TPKG_BINARY_ONLY=1`.
All 1,280 measured taskbar transitions and 1,280 visible input samples
completed. The software guest mapped Orbit in 398 ms. The two OpenGL guests
took 486 and 490 ms. The keyboard guest recorded 512 presses per condition.

| IRQ to application | Median | p95 |
| --- | ---: | ---: |
| Idle | 56.0 µs | 105.6 µs |
| Two CPU workers | 58.2 µs | 174.5 µs |

Use the [longer traces](#longer-keyboard-traces) to assess variation between
boots. The timings below pool repeated runs of the same Quickshell workloads.

Two Quickshell runs on the Ryzen 9950X used six fresh UEFI guests. Each
used AMD-Vi, 8 GiB, 1920×1080, KVM, LTO and a qualified MWAITX backend.
The two vCPUs ran on host CPUs 1 and 2. Helpers ran on the other LLC
(8–15 and 24–31). Guest processes had ordinary scheduler placement.
The loaded cases ran two CPU workers.

| Renderer | Boots | Mean first map | Idle CPU | Resident | Threads |
| --- | ---: | ---: | ---: | ---: | ---: |
| Pixman | 2 | 397 ms | 0.057% | 38.1 MiB | 8 |
| EGL | 4 | 496 ms | 0.077% | 55.1 MiB | 9 |

Each visible response cell gives **median / p95** in milliseconds for
320 keypresses. QEMU's RFB capture cadence contributes to these times.

| Renderer and client | Idle | Loaded |
| --- | ---: | ---: |
| Pixman GUI | 14.89 / 29.35 | 14.89 / 29.32 |
| Pixman terminal | 14.79 / 28.81 | 17.39 / 31.01 |
| EGL GUI | 18.46 / 32.13 | 18.96 / 32.67 |
| EGL terminal | 18.10 / 31.78 | 19.77 / 34.31 |

The corresponding IRQ-to-application medians were 53.2 µs at idle
and 110.6 µs under load across 1,024 presses per condition.

| EGL client, 240 intervals | Swaps/s | p95 interval |
| --- | ---: | ---: |
| 1280×720 window | 61.08 | 20.73 ms |
| 1920×1080 fullscreen | 57.81 | 18.10 ms |

These measurements cover guest swap completion. They cannot establish
physical refresh or key-to-photon latency.

### Taskbar and periodic work

Two more series exercised the taskbar. All 2,560 measured clicks produced
the expected transition. Each cell gives **median / p95** in milliseconds
for 320 clicks, including about 5 ms of button hold and QEMU refresh.

| Renderer and action | Idle | Loaded |
| --- | ---: | ---: |
| Pixman minimize | 29.66 / 44.55 | 30.12 / 44.53 |
| Pixman restore | 32.14 / 46.55 | 33.46 / 48.07 |
| EGL minimize | 30.87 / 49.83 | 33.02 / 53.07 |
| EGL restore | 38.20 / 49.37 | 35.00 / 50.19 |

A 70-second EGL observation included minute and inventory updates on the
isolated guest network. The panel consumed 19.03 ms of CPU time (0.027%
of one core) and committed seven times. Resident memory went from 54.93
to 55.30 MiB.

### Where cold starts spend time

Eight fresh EGL boots used 64 keys per load. The compositor recorded
each boundary on its event thread. The median first map took 493.5 ms.
The independent medians for each part were as follows.

| Interval | Time |
| --- | ---: |
| Launch to registry | 239.0 ms |
| Registry to layer | 169.8 ms |
| Layer to map | 84.0 ms |

Two earlier keyboard runs took 1.02 and 1.22 seconds to map Quickshell.
The compositor recorded no restart or renderer fallback. The delay did
not recur in the instrumented runs, so its cause remains open.

### Longer keyboard traces

Two additional boots used the same placements with forwarding timestamps
enabled. Each row pools 4,096 measured presses after warmup. One run
returned its logs over the console and the other used disk extraction.
Both collected the results after input stopped.

| Load | Median | p95 | p99 | Over 1 ms |
| --- | ---: | ---: | ---: | ---: |
| Idle | 48.0 µs | 57.3 µs | 87.0 µs | 2 |
| Loaded | 118.8 µs | 141.4 µs | 249.6 µs | 8 |

The loaded median varied between boots. On the faster boot the compositor
was runnable for about 6 µs while the seat packet was pending. The slower
boot spent about 50 µs runnable. These traces alone cannot identify which
work blocked delivery.

## Full demo boots

Two headless UEFI boots used the [demo image](tvvt.md) with a fresh ext2
root, graphical login and the optional Waybar panel. Both reached the desktop, locked, unlocked
and reported clean filesystems before ACPI S5. QMP captured the guest
scanouts and delivered keyboard and pointer input.

| Demo configuration | Checks |
| --- | --- |
| 1920×1080 | Launched Appearance, opened the protected sharing dialog, tiled a terminal with Appearance and inspected both thumbnails in the overview. |
| 1920×1080 and 1280×800, `TPKG_BINARY_ONLY=1` | Verified both scanout sizes and panel widths. Clicked each background terminal and printed a distinct color visible only there. Moved a window by shortcut and title-bar drag, then checked coverage on both during lock. |

The initial keyboard move left the right and bottom edges offscreen. The
placement tests now check both the configured size at 125% scale and the
visible pixels of a solid-color window after moving it in each direction.

### Changing panels on a demo image

A fresh 1920×1080 UEFI demo with `TPKG_BINARY_ONLY=1` and no panel override
opened Orbit. The dashboard opened from the panel and `tvvt-shell --status`
reported a private panel connection with software rendering. The hotplug
fixture also started Quickshell with no system preference file.

After `tvvt-shell --select waybar`, a new login started Waybar. Choosing
**System default** under **Panel at next login** in Appearance brought
back Orbit on the following login. The guest reached ACPI S5 and
`make -j32 root-check` passed all five ext2 checks on the 16 GiB root.

An EGL demo with `QEMU_VIRGL=1` reported `opengl`.
The dashboard showed DHCP and IPv6 addresses, CPU use, available memory and
root space. Selecting Bloom in the dashboard and Vector through the command
line moved the panel and changed the terminal's usable area without logging out.

With `QEMU_GPU_OUTPUTS=1920x1080,1280x800`, both displays reported OpenGL.
A second boot of that same root retained Bloom. Switching to Vector moved
both panels to the top. Independent captures confirmed the two scanout
sizes and separate Big Terminals. All three fresh demo configurations
accepted `TPKG_BINARY_ONLY=1`.

A second account with only its private group logged in on the two-output
demo. The dashboard could read CPU, memory, disk and both IP families.
Changing to Vector, locking through the dashboard and authenticating at
the protected prompt preserved both panels. Logging back in as root
restored that account's Orbit layout.

### Startup and image checks

| Reproduction | Result |
| --- | --- |
| Start the full set of supervised daemons against a cold disk | Concurrent directory reads could exhaust the prepaid block requests and report an I/O error. [Ordinary queue admission](storage.md#block-transport-validation) passed eight diagnostic and eight production boots without the error. The final offline filesystem check passed. |
| Shut down while the network provider still holds packets during startup | Pending cross-worker packets now retire before the backing pools. The production boots reported clean shutdown with no protocol error. |
| Verify the same 16 GiB demo volume and staging tree on the Ryzen build host | Reading back 20,698 staged entries took 57.1 s with individual `debugfs` invocations and 0.89 s with [streamed verification](writable-filesystems.md#separate-root-image-and-recovery). These times exclude package selection, image creation and boot. |

## WC performance measurements

`benchmark-tvvt-wc` runs four guests in sequence. `WC_RESULTS` gives each
series a common output prefix.

| Suffix | Measurement |
| --- | --- |
| `-egl` | Key to RFB-visible change with 160 key presses per case, then 120 animation frames per window geometry |
| `-pixman-latency` | Same key and load sequence using software rendering |
| `-pixman` | Live Waybar session, recovery and idle presentation count |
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

### Before and after

We pooled three runs of commit `e573658` and three WC13 runs on the same
Ryzen 9950X. Each used KVM, Q35, AMD-Vi, an 8 GiB guest, production LTO,
MWAITX and two vCPUs on cores 1 and 2. QEMU helpers ran on the other LLC.
The screen was 1920×1080. Two CPU workers competed with the desktop in
the loaded cases.

Each IRQ row covers 1,536 presses per build. The interval ends inside the
Wayland client's keyboard callback. Each rendering row covers 480 presses
per build and ends when the host RFB observer sees the changed pixels.
The latter includes a variable delay waiting for the viewer's next refresh.

| Workload | Before p50 / p95 / p99 | WC13 p50 / p95 / p99 | CPU worker throughput change |
| --- | ---: | ---: | ---: |
| IRQ to callback, idle (µs) | 44.70 / 69.44 / 94.07 | 52.91 / 74.12 / 102.93 | — |
| IRQ to callback, loaded (µs) | 103.93 / 147.85 / 187.74 | 111.50 / 181.07 / 190.30 | -0.4% |
| Pixman GUI, idle (ms) | 14.89 / 29.33 / 36.17 | 14.89 / 29.33 / 36.21 | — |
| Pixman GUI, loaded (ms) | 14.89 / 29.33 / 36.22 | 15.12 / 29.59 / 34.95 | -0.5% |
| Pixman terminal, idle (ms) | 14.80 / 28.80 / 29.75 | 14.79 / 28.80 / 29.75 | — |
| Pixman terminal, loaded (ms) | 15.15 / 29.71 / 31.77 | 15.13 / 29.59 / 31.20 | -0.1% |
| VirGL GUI, idle (ms) | 15.41 / 29.71 / 38.68 | 16.73 / 29.97 / 40.38 | — |
| VirGL GUI, loaded (ms) | 18.18 / 31.77 / 40.82 | 16.87 / 30.57 / 34.43 | +0.3% |
| VirGL terminal, idle (ms) | 15.13 / 29.70 / 31.20 | 15.15 / 29.72 / 31.31 | — |
| VirGL terminal, loaded (ms) | 18.80 / 32.67 / 34.77 | 19.30 / 32.84 / 34.88 | +0.9% |

The largest visible improvement was the loaded VirGL GUI. Its p95 fell
1.20 ms and p99 fell 6.39 ms. Idle VirGL GUI p50 rose 1.32 ms. The other
host-visible p95 changes were within 0.3 ms. CPU worker throughput stayed
within 1% across the pairs.

Keyboard delivery took longer in the final pooled comparison. The loaded
p95 ranged from 138 to 176 µs before and 172 to 183 µs after. Five loaded
presses exceeded 1 ms before and none after. The idle counts were zero
before and two after. The loaded p95 from input publication to client
callback rose from 92 to 146 µs. The earlier IRQ-to-driver and input-fetch
stages each had a lower p95.

### Keyboard delivery during redraws

Use `benchmark-wayland-keys TVVT_W9_TRACE=1 TVVT_W9_LOADS="idle cpu"
TVVT_INTERACTIVE_SAMPLES=512` to split the delivery path. In a separate
keyboard-only pair, loaded p95 fell from 167 to 132 µs. WC13 took 0.47 µs
at p95 between receiving a seat packet and forwarding its key. Time spent
waiting for the compositor and client varied across boots. The traced and
untraced comparisons disagree on the direction of the keyboard-only change.

Add `TVVT_KEY_POINTER=1` to keep the software cursor moving. We matched
the keyboard order and pointer workload for `TVVT_KEY_SEED` values 273,
274 and 275 and alternated which build ran first. The table pools 1,536
IRQ-to-callback samples per build and load. The probes add overhead, so
compare columns within a row.

| Mixed input | Before p50 / p95 / p99 (µs) | WC13 p50 / p95 / p99 (µs) | Presses over 1 ms, before → WC13 |
| --- | ---: | ---: | ---: |
| Idle | 51.32 / 199.46 / 842.69 | 52.94 / 207.16 / 444.37 | 11 → 12 |
| Loaded | 112.32 / 547.84 / 2,086.25 | 114.46 / 281.60 / 724.58 | 40 → 14 |

Loaded p95 fell in all three pairs. Background throughput rose 0.9%.
In the 14 remaining loaded delays over 1 ms, 25.82 of the 25.91 ms waiting
for seat packets overlapped a frame callback. Only 0.18 ms overlapped
observed runnable time. These intervals can overlap each other. The next
place to investigate is work inside the frame callback before the
compositor returns to input dispatch.

### Terminal input under CPU load

Before the PTY change, the loaded Pixman terminal median rose from 15.15
to 16.80 ms at the viewer in an initial three-boot comparison.
To separate guest work from the viewer refresh, we added PTY timestamps to
`TVVT_W9_TRACE=1`. The client records a timestamp after each key read.
The collector matches it to the surrounding dispatch and terminal surface
commit, excluding shell commands. Each row pools three additional boots
with 256 measured keys each.

| Pixman build | Dispatch to PTY read p50 / p95 (ms) | Dispatch to presenter completion p50 / p95 / p99 (ms) | RFB p50 / p95 (ms) |
| --- | ---: | ---: | ---: |
| Before WC, same probe | 0.38 / 2.57 | 2.10 / 4.54 / 5.85 | 16.93 / 30.49 |
| WC13, polling for each write | 0.26 / 1.83 | 2.01 / 4.24 / 5.57 | 16.84 / 30.38 |
| WC13, write before polling | 0.26 / 1.68 | 1.40 / 3.78 / 5.77 | 16.66 / 29.96 |

The earlier viewer difference did not recur. The last change skips a
readiness poll when a nonblocking write accepts the entire batch. It
lowered median and p95 response times in the guest. The p99 change was
small and went in the other direction. A typical forced RFB refresh
takes about 30 ms, so improvements inside the guest can be hard to see
at the host.

### Fullscreen presentation

The three baseline boots and three WC13 boots each contributed 120 measured
swaps per mode. Throughput uses total frames divided by total elapsed time.
These are guest swap intervals. They do not measure physical scanout.

| Mode | Before fps | WC13 fps | Before p50 / p95 / p99 (ms) | WC13 p50 / p95 / p99 (ms) |
| --- | ---: | ---: | ---: | ---: |
| Window, 1280×698 | 58.35 | 58.15 | 17.33 / 18.43 / 20.24 | 17.36 / 18.65 / 20.11 |
| Fullscreen, 1920×1080 | 58.66 | 58.93 | 17.27 / 18.68 / 20.15 | 16.91 / 17.41 / 18.59 |

The three WC13 boots each sent 129 frames directly to the presenter.
Fullscreen intervals improved relative to the older build. The comparison
below isolates the effect of changing presentation policy within WC13.

Two WC13 VirGL runs at 1920×1080 used the same key sequence and animation.
Each presented 1,082 frames across the login, latency and animation phases.
The swap statistics cover only the 120 measured fullscreen swaps.

| Policy | Direct frames | Compositor pixels exported | Fullscreen fps | Swap p50 / p95 (ms) |
| --- | ---: | ---: | ---: | ---: |
| Force composition | 0 | 2,243,635,200 | 57.61 | 17.37 / 17.79 |
| Allow direct presentation | 129 | 1,976,140,800 | 58.77 | 16.92 / 18.46 |

Direct presentation avoided 129 full-image exports, including frames
outside the measured swaps. Median swap time fell slightly. The p95
increased in this pair and fell slightly in an earlier run. The repeatable
gain is the reduction in compositor work.

### Shared interrupt measurements

The virtio GPU can report command completion and a connector change on
one interrupt. Waking both the hotplug dispatcher and the thread waiting
for a GPU command made them compete for the same queue lock. WC12 wakes
the queue owner first. It records any topology change before rearming.
The dispatcher watches the device directly while that queue is idle.

In a separate instrumented run, a GUI application received 256 measured
presses with two busy CPU workers. These guest timestamps start at desktop
key dispatch and end when the presenter reported completion.

| Shared display interrupt policy | p50 (ms) | p95 (ms) | p99 (ms) |
| --- | ---: | ---: | ---: |
| Wake both waiters | 3.10 | 11.08 | 17.77 |
| Prefer queue owner, first run | 2.02 | 5.25 | 16.56 |
| Prefer queue owner, repeat | 1.95 | 5.16 | 15.74 |

These times include the client and compositor. The host can observe an
update later, depending on the virtual display's refresh cycle.

## Earlier input-to-pixel measurements

Add `TVVT_NATIVE_LATENCY=1 TVVT_NATIVE_RENDERER=egl` to `test-tvvt-native`
on the Ryzen reference host for the W4 observer. The initial run used AMD-Vi
at 1920×1080 with two guest vCPUs on one host LLC and QEMU helpers on the
other. The guest used VirGL without a panel or debug tracing.

| RFB-observed key-to-pixel samples | p50 | p95 | p99 |
| ---: | ---: | ---: | ---: |
| 1,000 | 17.73 ms | 31.08 ms | 34.47 ms |

The samples include host input and capture overhead.

## Desktop interactivity benchmark

`make -j32 benchmark-tvvt-interactive IOMMU_TEST_VENDOR=amd` starts the
Pixman desktop with Waybar and the TVVT background after a real VT login.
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

The [W9 benchmark](graphics-render-plan.md#wayland-w9) adds storage and GPU
load, joined guest timings and EGL frame pacing. The
[keyboard delivery benchmark](graphics-render-plan.md#wayland-key-latency)
keeps the window static and times guest IRQ entry to the client callback.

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

### Historical Ryzen KVM results

The 1920×1080 AMD-Vi runs used two guest vCPUs, 8 GiB RAM, and 300 samples per
case. The baseline used the desktop and wlroots from `948d5c2`. Values are
host-observed p50 / p95 / p99 in milliseconds.

| Renderer | Case | Baseline | With frame pacing and damage snapshots |
| --- | --- | ---: | ---: |
| Pixman | GUI idle | 15.9 / 28.8 / 30.5 | 15.9 / 28.8 / 30.1 |
| Pixman | GUI loaded | 16.8 / 29.8 / 42.4 | 16.7 / 29.6 / 37.3 |
| Pixman | Terminal idle | 21.4 / 35.4 / 37.0 | 15.3 / 28.5 / 29.8 |
| Pixman | Terminal loaded | 27.2 / 44.1 / 47.8 | 17.6 / 30.6 / 34.5 |
| VirGL | GUI idle | 17.9 / 31.8 / 44.9 | 17.5 / 30.8 / 32.4 |
| VirGL | GUI loaded | 19.4 / 34.6 / 43.1 | 19.0 / 32.7 / 34.9 |
| VirGL | Terminal idle | 20.4 / 34.4 / 35.4 | 17.6 / 30.6 / 32.1 |
| VirGL | Terminal loaded | 26.0 / 42.4 / 45.2 | 20.4 / 34.8 / 39.2 |

The pacing-only VirGL run reached 31.8 ms p99 for the idle GUI case. Its
loaded terminal p95 was 42.5 ms. With damage snapshots enabled, 2,032
partial VirGL uploads copied 42.1 MB. Full snapshots of those buffers would
have copied 10.3 GB. Raw samples and placement reports from these runs are
under `build/tvvt-interactive/`.

| 1920×1080 native demo session | AMD virtual IOMMU | Intel virtual IOMMU |
| --- | --- | --- |
| Pixman with Waybar | Passed | Passed |
| VirGL with Waybar and a fullscreen GLFW/EGL client | Passed | Passed |
| Pixman presents in a one-second idle sample | 1 | 1 |
| VirGL presents in a one-second idle sample | 2 | 2 |

The native checks covered clock text, task minimization, restoration and close,
VT switching with a live window, and recovery after killing the panel and
compositor. The nested desktop, graphical greeter and seat regression suites also
passed with both virtual IOMMUs. A full-size demo built from cached packages
passed graphical login, automatic desktop startup, logout and relogin, and
clean ACPI shutdown from the text VT.

The terminal uses two SHM buffers in the wlroots session because a renderer can
retain the front until it receives a replacement. Each buffer tracks stale rows
and its prior cursor. TVVT repairs the selected buffer against its own contents
and reports Wayland damage against the last committed frame. The compositor can
then update pixels that changed on screen even if the recycled buffer already
contains their new values.

The original compositor missed a color change in the two-buffer regression.
The updated native path passed with both virtual IOMMUs. A separate demo run
alternated htop and Vim eight times, selecting and clearing shell text between
applications and checking that each exit restored the same pixels.
