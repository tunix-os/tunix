# Tunix Virtual VT {#tvvt_terminal}

`tvvt` opens the account's login shell in a single fullscreen graphical
terminal. From a local foreground login, run `startwayland`. To start at the
graphical greeter, boot with `make -j32 demo DEMO_LOGIN_POLICY=graphical`. The
greeter presents a white `login: ` prompt on black and hides password input.
First-account setup and rejected-login feedback use the same screen.

| Input | Action |
| --- | --- |
| Ctrl+Alt+F12 | Switch between the graphical session and its physical text VT. At the greeter, dismiss it for one text login. |
| Ctrl+Alt+Backspace | End the graphical session. |
| Wheel | Move by rows through scrollback when applications leave mouse tracking disabled. |
| Pointer | The up-left arrow (U+2196) points at the click location. |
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

QEMU demo attaches a USB HID mouse by default. Physical boots with USB
enabled route standard relative HID mice through the same input service.
See the [USB guide](usb.md) for the device path.

## Appearance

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

## Nested desktop development

Build the `tunix-desktop` port and run `startwayland -- /usr/bin/tunix-desktop`
from a local login. An existing Wayland session can also start `tunix-desktop`
directly. This profile uses wlroots with a nested Pixman output. The existing
fullscreen terminal remains the default `startwayland` session while the native
desktop backend is developed.

| Component | Behavior |
| --- | --- |
| Background | The compositor opens a private connection for one `tvvt` client. Its controlling shell opens independent GUI connections through the public session socket. The app ID carries no background authority. |
| Applications | Ordinary XDG toplevels stack over the terminal. Mapping and clicking a window can focus it. Fullscreen covers the output, with the terminal and panel retained underneath. |
| Panel | `--panel /path/to/program` launches the session's layer-shell client. Its visible exclusive zone defines the terminal work area. A panel exit restores the area. |
| Mouse pointer | The dark upstream Vimix cursor set is installed by `vimix-cursors`. `XCURSOR_THEME` and `XCURSOR_SIZE` override the session defaults. wlroots uses each image's hotspot and accepts named shapes and pointer surfaces from the focused client. |

Run `make -j32 test-tvvt-desktop IOMMU_TEST_VENDOR=amd LTO_DEFAULT=1` or use
`IOMMU_TEST_VENDOR=intel`. The fixture starts a real `tvvt` PTY and launches a
Wayland client from its shell environment. A private layer-shell panel reserves
space. Captured parent pixels check the work area, fullscreen transitions, panel
exit, and the Vimix pointer near its hotspot. The probe also checks focus across
overlapping windows and the surviving terminal. The public application
connection cannot bind the panel global.
[Vimix cursor assets](https://github.com/vinceliuice/Vimix-cursors).

The terminal uses two SHM buffers in the wlroots session because a renderer can
retain the front until it receives a replacement. Each buffer tracks stale rows
and its prior cursor, letting the terminal repaint changed cell spans while
the other buffer is held by the compositor.
