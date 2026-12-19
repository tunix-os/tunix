# The Big Terminal and terminal windows {#tvvtt_guide}

`tvvtt` (TVVT Terminal) runs a PTY and draws the terminal in a Wayland surface. Each monitor
can have a persistent Big Terminal behind its windows. Use **Super+Enter**
to open an independent window. From a foreground text login,
`startwayland --terminal-only` gives one terminal the entire display.

Use `tvvtt -e PROGRAM [ARG...]` to run a command in its own terminal window.
The window closes when the command exits. [GIO](gvfs.md) uses this interface
for desktop entries with `Terminal=true`. Arguments go directly to the program,
so filenames with spaces or shell metacharacters stay intact.

## Input and color

| Input | Action |
| --- | --- |
| Ctrl+Alt+F12 | Switch between the graphical session and its physical text VT. At the greeter, dismiss it for one text login. |
| Ctrl+Alt+Backspace | End the graphical session. |
| Wheel | Move by rows through scrollback when applications leave mouse tracking disabled. |
| Pointer | The desktop defaults to the Vimix cursor theme. The dedicated `twc` session uses the up-left arrow (U+2196). |
| Shift+Page Up / Page Down | Move one viewport through the primary screen’s scrollback. Plain Page Up and Page Down go to the foreground application. |
| Left drag | Select text and publish it as the primary selection. |
| Shift + left drag | Select text while an application has enabled mouse tracking. |
| Middle click | Paste the primary selection. Use Shift to override a program’s mouse tracking. |
| Ctrl+Shift+C | Copy the selected text to the regular clipboard. |
| Ctrl+Shift+V | Paste text from the regular clipboard. |

Use **TVVT Settings → Shortcuts** to change Page up, Page down, Copy and
Paste. Both the Big Terminal and windowed terminals follow these bindings.
A disabled binding passes through to the PTY. The keys in the account
overlay are `terminal.key.page_up`, `terminal.key.page_down`, `terminal.key.copy`
and `terminal.key.paste`. Use XKB chords or `off`.

The two selections work between Wayland clients on the same seat. `tvvtt`
streams text through nonblocking pipes, so a slow reader can leave another
transfer in progress. Paste accepts UTF-8 text, tabs and line breaks. It strips
embedded escape sequences’ control bytes and adds the bracketed-paste
delimiters itself when the foreground program requests them. The dedicated
`twc` session uses its terminal’s local selection for both paste commands.

The terminal sends each input batch in a nonblocking PTY write. A short or
blocked write leaves the remaining bytes queued until the PTY is writable.
While waiting, the terminal keeps handling Wayland events and stops reading
more clipboard data.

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

In the single-screen `make demo`, move the host pointer over the QEMU display
to control TVVT. The extended desktop uses relative mouse motion across
monitors. Both input types use the same input service.
See the [USB guide](usb.md) for the device path.

## Fonts, history and colors

Set defaults in `/etc/tvvt.conf`. The authenticated terminal reads
`~/.config/tvvt/config` afterward. Use one `key=value` assignment per line.
A line beginning with `#` is a comment.

| Setting | Default and format |
| --- | --- |
| `font`, `fallback` | Absolute FreeType font paths. Defaults are the packaged Fira Code and GNU Unifont faces. |
| `emoji_font` | Absolute path to a color bitmap font. Defaults to the packaged Noto Color Emoji face. An empty value disables color emoji. |
| `pixels` | 16 pixels. |
| `foreground`, `background` | `#aaaaaa` and `#000000`. |
| `color0` through `color255` | The xterm palette in ANSI index order. Each override takes `#rrggbb`. |
| `bold` | `0` by default. Set `1` to draw bold glyphs for SGR 1. |
| `bold_bright` | `1` uses bright palette entries for bold text in the first eight ANSI colors. This works independently of glyph weight and takes effect on existing text and scrollback when applied. Explicit bright colors and RGB colors keep their original values. |
| `antialias` | `rgb` is the default. Choose `bgr` for reversed subpixels, `gray` for grayscale or `mono` for hard edges. Applying this setting preserves the grid size and scrollback. Color emoji keep their own bitmap rendering. |
| `cursor`, `blink` | `underline` and `1`. Other shapes are `block` and `bar`. |
| `history_bytes` | 8 MiB. History grows with use and evicts the oldest rows at this budget. |
| `greeter_foreground`, `greeter_background` | `#ffffff` and `#000000`. Only the system file defines these values. |

The [TVVT Settings app](tvvt.md#appearance) applies per-account `terminal.` overrides
last. Changing font size preserves the PTY and sends the foreground job its new size.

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

Use `clear` to clear the visible terminal and move the cursor home. The terminal
keeps its scrollback.

The parser composes common Latin sequences such as `e` followed by U+0301.
Scrollback retains soft-wrap boundaries for selection. Only primary-screen
rows enter history.

## Ownership and rendering


`tvvtt` compares its dirty cells with its previous frame. It submits the changed
spans through a shared pixel buffer and waits for release before touching that
buffer again. The software compositor snapshots the affected spans before release,
then presents them through the native display path. The fullscreen session
schedules prompt repaint after idle and limits sustained repaint to the
advertised refresh interval.

At fractional output scales the terminal negotiates a viewport and rasterizes
at the preferred scale. PTY dimensions follow logical cells. Hiding a Big
Terminal or detaching a monitor keeps its PTY alive. Ending the session
closes the master and discards its history and local selection.

## Validation

Run `make -j32 test-terminal-screen` and
`make -j32 test-wayland-greeter IOMMU_TEST_VENDOR=amd` or repeat with
`IOMMU_TEST_VENDOR=intel`. The VM fixture uses a disposable disk root, provisions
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
