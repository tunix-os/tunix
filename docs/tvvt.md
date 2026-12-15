# Tunix Virtual VT {#tvvt_terminal}

`make demo` opens the graphical greeter. Log in as `root` with an empty
password to start the desktop with Waybar and a TVVT terminal running zsh.
The greeter presents a white `login: ` prompt on black and hides password
input. Use `DEMO_LOGIN_POLICY=graphical` to try first-administrator setup or
`DEMO_LOGIN_POLICY=demo` for a text login.

From a local foreground text login, `startwayland` opens the same desktop and
`startwayland --terminal-only` opens the standalone fullscreen terminal.
Use `shutdown` or `reboot` from TVVT to start the normal init-managed power
sequence. See [shutdown and reboot](power.md).

| Input | Action |
| --- | --- |
| Ctrl+Alt+F12 | Switch between the graphical session and its physical text VT. At the greeter, dismiss it for one text login. |
| Ctrl+Alt+Backspace | End the graphical session. |
| Wheel | Move by rows through scrollback when applications leave mouse tracking disabled. |
| Pointer | The desktop uses the Vimix cursor theme. The standalone terminal uses the up-left arrow (U+2196). |
| Ctrl+Shift+Page Up / Page Down | Move one viewport through the primary screen’s scrollback. Plain Page Up and Page Down go to the foreground application. |
| Left drag | Select text to copy into the session-local selection. |
| Shift + left drag | Select text while an application has enabled mouse tracking. |
| Middle click or Ctrl+Shift+V | Paste the selection. Use bracketed paste when the application requests it. |

Shells and applications use an ordinary controlling PTY. Applications can
request SGR mouse tracking, an alternate screen and cursor shapes.
`TERM=xterm-256color` exposes standard cursor keys and 256 indexed colors to
curses and tools such as `ls --color=auto`. `TERM_PROGRAM=tvvt` identifies the
frontend for application-specific defaults. `COLORTERM=truecolor` advertises
24-bit foreground and background colors. A configure event changes the PTY
window size and signals the foreground job.

| Color mode | Example SGR parameters |
| --- | --- |
| Indexed foreground and background | `38;5;208` and `48;5;17` |
| RGB foreground and background | `38;2;255;128;0` and `48;2;16;32;48` |
| Colon-delimited RGB | `38:2::255:128:0` (optional color-space field) |

RGB values survive scrolling, selection, reverse video and alternate-screen
switches. Palette overrides apply to indexed colors. The physical text VT
retains its existing palette.

In `make demo`, move the host pointer over the QEMU display to control TVVT.
The emulated USB tablet and physical relative mice use the same input service.
See the [USB guide](usb.md) for the device path.

## Appearance

Click **Appearance** on Waybar or run `tunix-appearance` from the desktop
terminal. **Apply** saves the account's preferences and refreshes the current
desktop. Changing Waybar's stylesheet leaves the bar and task buttons running.
A font size change resizes the terminal grid and notifies the foreground job
through its existing PTY. Reducing the scrollback budget evicts the oldest rows.

| Page | Controls |
| --- | --- |
| Desktop | Independent Waybar and title-bar palettes, a window-frame style, and an accent color picker. Midnight, Light and Forest use bundled palettes. Follow Waybar and Follow TVVT use the local theme files. |
| Terminal | Font file and pixel size, foreground and background, bold glyphs, bright colors for bold text, text antialiasing, cursor shape and blinking, and the scrollback budget in MiB. Zero disables scrollback. |

| Frame style | Appearance |
| --- | --- |
| Trace | The default. A one-pixel outline, low-profile title bar, and square GTK controls. |
| Vector | Two-pixel outlines, angled details on compositor-drawn titles, and compact GTK headers. |
| Classic | The legacy TVVT frame geometry and GTK control spacing. |

The accent colors active window outlines, Waybar highlights, and GTK 3
selection, focus and action controls. It updates open windows. GTK 3 applies
the selected frame style to its own title bars. Other toolkits that draw
their own title bars control their appearance.

Preferences are stored in `$XDG_CONFIG_HOME/tunix-desktop/appearance.conf` or
`~/.config/tunix-desktop/appearance.conf`. Set `frame_style=classic`, `trace`,
or `vector` and use `accent=#RRGGBB` for a custom accent. Terminal settings in
that file use a `terminal.` prefix and override the corresponding keys below. **Restore Defaults**
loads the shipped controls so you can review them before applying.

Set defaults in `/etc/tvvt.conf`. The authenticated terminal reads
`~/.config/tvvt/config` afterward. Use one `key=value` assignment per line.
A line beginning with `#` is a comment.

| Setting | Default and format |
| --- | --- |
| `font`, `fallback` | Absolute FreeType font paths. Defaults are the packaged Fira Code and GNU Unifont faces. |
| `emoji_font` | Absolute path to a color bitmap font. Defaults to the packaged Noto Color Emoji face. An empty value disables color emoji. |
| `pixels` | 13. The default face gives 8×16 cells. |
| `foreground`, `background` | `#aaaaaa` and `#000000`. |
| `color0` through `color255` | The xterm palette in ANSI index order. Each override takes `#rrggbb`. |
| `bold` | `1` enables bold glyphs for SGR 1. |
| `bold_bright` | `1` uses bright palette entries for bold text in the first eight ANSI colors. This works independently of glyph weight and takes effect on existing text and scrollback when applied. Explicit bright colors and RGB colors keep their original values. |
| `antialias` | `gray` is the default. Use `mono` for hard edges, or `rgb` / `bgr` for a matching horizontal LCD subpixel order. Applying this setting preserves the grid size and scrollback. Color emoji keep their own bitmap rendering. |
| `cursor`, `blink` | `underline` and `1`. Other shapes are `block` and `bar`. |
| `history_bytes` | 8 MiB. History grows with use and evicts the oldest rows at this budget. |
| `greeter_foreground`, `greeter_background` | `#ffffff` and `#000000`. Only the system file defines these values. |

Fira Code supplies cell dimensions. GNU Unifont supplies missing characters,
including BMP CJK. FreeType caches text masks and decodes Noto's color
bitmaps. Unicode's default emoji presentation and the U+FE0F emoji and
U+FE0E text selectors choose the face. Each glyph fits its base character's
existing one- or two-cell span, and selection keeps the presentation selector.
Emoji ligatures such as flags, skin-tone combinations and ZWJ sequences,
general shaping and bidirectional layout remain future work.
[Noto Emoji](https://github.com/googlefonts/noto-emoji).

For color-only emphasis, turn off **Draw bold glyphs** and leave **Show bold
text in bright color** enabled.

Use `clear` to clear the visible terminal and move the cursor home. TVVT
keeps its scrollback.

The parser composes common Latin sequences such as `e` followed by U+0301.
Scrollback retains soft-wrap boundaries for selection. Only primary-screen
rows enter history.

## Ownership and rendering

The prelogin process draws using only the granted display and input
descriptors and a private dialog with the login worker. The login worker
passes credentials to user-srv and starts the compositor under the
authenticated account. Display-srv owns the native seat and output handoff.
The shell inherits its account state and fresh PTY. Closing the graphical
session closes the PTY master and discards the terminal's history and selection.

`tvvt` compares its dirty cells with its previous frame. It submits the changed
spans through a shared pixel buffer and waits for release before touching that
buffer again. The software compositor snapshots the affected spans before release,
then presents them through the native display path. The fullscreen session
schedules prompt repaint after idle and limits sustained repaint to the
advertised refresh interval.

## Validation

Run `make -j32 test-terminal-screen` and
`make -j32 test-wayland-greeter IOMMU_TEST_VENDOR=amd` or repeat with
`IOMMU_TEST_VENDOR=intel`. The VM fixture uses a disposable ext2 root, provisions
a regular account, checks a failed password, and validates the real shell's PTY,
glyph pixels, exact RGB colors, color and text emoji presentation, indexed and
automatic `ls` color, the pointer shape and hotspot, USB wheel and keyboard
scrollback, Unicode selection, appearance overrides and exit. Add
`TVVT_TEST_APPS=1` to exercise mouse positioning in Vim and F2 Setup in htop.
Use `test-wayland-login` for the independent compositor and display-srv
crash and restart checks. `LTO_DEFAULT=1` selects the demo build profile
for the same fixture.

The Ryzen 9950X QEMU fixture sampled eight PTY echoes per condition at
1920×1080. It compares the same terminal in the regular compositor and
in the fullscreen session. The loaded case updates 16 rows continuously
while the top row receives PTY echo.

| Virtual IOMMU | Prompt repaint, idle median | Prompt repaint, loaded median | Regular refresh timer, idle median |
| --- | ---: | ---: | ---: |
| AMD-Vi | 9.0 ms | 14.1 ms | 24.1 ms |
| VT-d | 9.5 ms | 14.4 ms | 24.2 ms |
| AMD-Vi, full LTO | 9.0 ms | 17.4 ms | 24.5 ms |

These samples include QEMU capture overhead. Panel latency requires a
physical measurement.

## wlroots desktop

Demo images include `tunix-desktop` and `waybar`. The default session uses
native Pixman with Waybar. To try native EGL, boot with
`make -j32 demo QEMU_VIRGL=1 DEMO_LOGIN_POLICY=demo` and run
`startwayland --gpu` from the text login shell. Use `startwayland --desktop`
for a desktop without the panel or add `--panel /path/to/program` to choose a
different panel. Within an existing Wayland session, run `tunix-desktop` to
use the nested Pixman backend.

SDL 2 applications such as Chocolate Doom use Wayland shared-memory buffers
when EGL is unavailable. On the native EGL desktop, SDL can use GLES through
Mesa and VirGL.

| Component | Behavior |
| --- | --- |
| Background | The compositor opens a private connection for one `tvvt` client. Its controlling shell opens independent GUI connections through the public session socket. The app ID carries no background authority. |
| Applications | Ordinary XDG toplevels stack over the terminal. The compositor and client negotiate frames through `xdg-decoration`. Clients can draw their own decorations. |
| Window controls | Drag the title bar to move a framed window or drag an edge to resize it. The buttons minimize, toggle maximize, and request close. Maximizing uses the panel-adjusted work area. Fullscreen covers the entire output. |
| Panel | `--panel /path/to/program` launches the session's panel over a private connection. Waybar discovers the monitor through `xdg-output`. The visible layer-shell exclusive zone defines the work area. The compositor restores the area when the panel exits and then retries the panel. |
| Taskbar | The panel connection also receives `wlr-foreign-toplevel-management` for Waybar's `wlr/taskbar` module. It can list and control mapped application windows, including minimized ones. The background terminal is excluded. Ordinary connections receive neither panel global. |
| Mouse pointer | The dark upstream Vimix cursor set is installed by `vimix-cursors`. `XCURSOR_THEME` and `XCURSOR_SIZE` override the session defaults. wlroots uses each image's hotspot and accepts named shapes and pointer surfaces from the focused client. |
| Desktop shortcuts | Super+Escape raises or lowers the terminal. Ctrl+Alt+F12 switches between the desktop and its text console. Ctrl+Alt+Backspace exits a native graphical session. |

### Native rendering and recovery

The compositor redeems the same scoped foreground-login handoff as the
terminal-only session. The seat and scanout descriptors go directly to the
compositor. Applications and the panel receive ordinary Wayland connections.
The bar can manage application windows within that session. It receives no
seat control, GPU queue ownership or modesetting authority.

| Path | Ownership and data movement |
| --- | --- |
| Pixman | The render target aliases the leased pixel buffer. Commit submits the damage rectangles and waits for the driver's retirement acknowledgement before writing the target again. |
| EGL | The native renderer imports fenced, immutable Mesa allocation leaves from the same GPU provider. Its own texture pin allows a redraw after releasing the client's Wayland buffer. Checked SHM clients upload changed rectangles. The compositor renders damaged regions to a persistent GPU target and presents through the existing GPU lease. The provider may blit the complete target for scanout. |
| VT switch | The compositor releases the previous buffer and lease before acknowledging suspension. It retains the scene, reacquires the display and input descriptors on resume, and repaints before acknowledging readiness. |
| Compositor exit | Display policy restores the original text VT when the private compositor control channel closes. The panel has its own process and a retry delay. |

Waybar reads `/etc/xdg/waybar/config.jsonc` and `style.css` by default.
Personal files under `~/.config/waybar` override those defaults. The Appearance
presets select only the stylesheet and retain Waybar's module layout and
configuration. The panel shares the desktop's Wayland pointer, keyboard, and
clipboard protocols.

| Module | Tunix behavior |
| --- | --- |
| `wlr/taskbar` | Activate, minimize, or close application windows. |
| `cpu` | Interval utilization across logical CPUs, from native per-CPU accounting. |
| `memory` | Active RAM use. The tooltip includes the file cache and available memory. |
| `disk` | Root filesystem use via `statvfs`. Set `paths` to monitor additional mounts. |
| `network` | Address and interface information from the session's network context. Optionally specify an `interface` name. |
| `user` | The current login name and a tooltip with uptime. |
| `clock` | Local date and time. Hover for the calendar and scroll to change months. |
| `custom/appearance` | Open the GTK settings app. |

CPU, memory and network sampling run off the GTK thread. The clock's numeric
format uses the C locale while GTK and TVVT use the account's UTF-8 locale.
The appearance protocol sends a reload request to the current compositor.
The terminal and panel receive their private updates through their existing
connections. Version 2 also publishes frame style and accent to local Wayland
clients that bind the protocol. GTK 3 applies these through its normal Wayland
event loop. GTK application CSS and user CSS retain priority.

### Window frame theme

The compositor reads `/etc/tunix-desktop.conf` and then
`$HOME/.config/tunix-desktop/theme` at session startup. Set one value per line
with no spaces around `=`. A user's theme overrides individual system defaults.
Select Classic for custom border and title heights. Trace and Vector supply
their own dimensions.

| Key | Value | Example |
| --- | --- | --- |
| `active`, `inactive` | Focused and unfocused frame colors in `#RRGGBB` | `active=#314762` |
| `border` | Border width in pixels, from 1 to 16 | `border=3` |
| `title_height` | Title-bar height in pixels, from 16 to 96 | `title_height=26` |
| `buttons` | Left-to-right permutation of `-` for minimize, `+` for maximize/restore, and `x` for close | `buttons=-+x` |
| `font` | Absolute path to a FreeType-readable title font | `font=/usr/share/fonts/truetype/firacode/FiraCode-Regular.ttf` |

### Validation

Run `make -j32 test-tvvt-desktop IOMMU_TEST_VENDOR=amd LTO_DEFAULT=1` or use
`IOMMU_TEST_VENDOR=intel`. The fixture starts a real `tvvt` PTY and launches a
Wayland client from its shell environment. It checks both decoration modes,
configured frame colors and button order, mouse move and resize, taskbar
publication and control, and the Vimix pointer near its hotspot. It also checks
focus, fullscreen, a private keymap mapping and live keystroke, panel exit, and
the authority boundary between the panel and ordinary clients.
[Vimix cursor assets](https://github.com/vinceliuice/Vimix-cursors).

Use `test-tvvt-native` to exercise native scanout with an authenticated
foreground login. `TVVT_NATIVE_PANEL=gtk` selects the GTK window and layer-shell
probe. `TVVT_NATIVE_PANEL=waybar` selects the packaged applets and Appearance.
The fixture opens Appearance from Waybar, changes the running panel and frame
themes, and checks the accent pixels in Waybar, GTK 3, and a compositor-drawn
frame. It also checks the terminal palette and PTY grid in the same shell and
reads back the saved preferences.
`TVVT_NATIVE_RENDERER=egl` adds an independent VirGL client and the fullscreen
transition. Add `TVVT_TEST_APPS=1` to check damage when reusing two buffers
and to repeat the htop alternate-screen transition. Run AMD and Intel virtual
IOMMUs sequentially. The fixture stores
display-path, idle-presentation and host-observed taskbar timings in the
per-run login report under `build/tvvt-native`. Host observations include
QEMU input and screen capture overhead.
Add `TVVT_NATIVE_LATENCY=1 TVVT_NATIVE_RENDERER=egl` on the Ryzen reference
host to record 1,000 key-to-pixel samples through the existing W4 observer.
The reference run used AMD-Vi at 1920×1080, with two guest vCPUs pinned to
one host LLC and QEMU helpers on the other. It used the native VirGL
compositor in a separate session without the panel or debug tracing.

| RFB-observed key-to-pixel samples | p50 | p95 | p99 |
| ---: | ---: | ---: | ---: |
| 1,000 | 17.73 ms | 31.08 ms | 34.47 ms |

The samples include host input and capture overhead. Use the same placement
and observer to compare future compositor and scheduler changes in W9.

### Desktop interactivity benchmark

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

`benchmark-wayland-w9` adds storage and GPU load, joined guest timings and
EGL frame pacing. [W9 benchmark](graphics-render-plan.md#wayland-w9)
`benchmark-wayland-keys` times guest keyboard IRQ entry to a Wayland client
callback with a static window. [Keyboard delivery benchmark](graphics-render-plan.md#wayland-key-latency)

Both profiles use QEMU's EGL headless display listener with RFB capture to
keep the host refresh cadence fixed. The listener also works with the guest's
software renderer and avoids RFB's adaptive idle polling. The RFB frontend
typically took about 30 ms for a forced refresh here.
It uses a different update path for damage, so treat that interval as a
control and report the observed percentiles directly. The benchmark covers a
localized redraw and CPU contention. Application startup, continuous
animation, and physical input-to-photon time need separate measurements.

Native frame pacing counts composition and synchronous presentation against
the advertised refresh interval. VirGL and Pixman snapshot only the damaged
rectangles for partial XRGB8888 and ARGB8888 updates. They stage every
rectangle before publishing the complete texture update. Pixman retains one
private texture per such surface and reads it directly when repainting an
unchanged surface. Initial texture creation and generic data-pointer access
still take full snapshots.

#### Ryzen KVM measurements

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
