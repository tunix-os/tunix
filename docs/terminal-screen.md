# Userspace terminal screen

The signed terminal service owns the boot-sized Unicode cell grid,
ANSI parser, colors, cursor and one alternate screen. Normal application writes
still use terminal descriptors and existing direct/mediated transports. Line
processing precedes screen parsing. Output packets may split escape sequences;
parser state survives packets. Parameters (eight), numeric values and escape
length (64 bytes) are bounded. Unsupported commands are ignored. This is not a
complete VT100/xterm emulator. Resize, scrollback, OSC commands and terminal
query responses remain outside the supported command set.

Physical virtual terminals decode UTF-8 by default. Each VT keeps its own
decoder state across output packets. Malformed input displays a replacement
glyph and leaves subsequent ASCII controls available to the parser. Login and
bootstrap shells advertise `LANG=C.UTF-8`. PTYs carry the original bytes for
their readers.

The GOP font covers ASCII, Latin-1 Supplement, box drawing and block elements
using [public-domain font8x8 glyphs](https://github.com/dhepper/font8x8). VGA
translates supported scalars to CP437. Both display a question mark for missing
glyphs. The parser uses libc's Unicode width data. Zero-width marks consume no
cells and are omitted visually. A double-width character occupies a question
mark and a blank, wrapping the pair together before placement when necessary.
Each cell carries its scalar and color attributes through the existing batched
display channel. Kernel diagnostic text still uses its byte-oriented path.

`test-terminal-screen` covers fragmented and malformed UTF-8 and wrapping.
`test-busybox-default-uefi` compares framebuffer pixels for accented text and
box drawing, and `test-busybox-default` checks the corresponding VGA slots.

Supported controls include CR/LF/BS/tab, CSI H/f, A/B/C/D/E/F/G/d, erase J/K (0/1/2),
insert/delete/erase characters (@/P/X), insert/delete lines (L/M), scrolling
regions (r), forward/reverse scrolling (S/T and ESC D/M), and cursor save/restore
(CSI s/u and ESC 7/8).
SGR supports reset/bold/reverse-video/basic foreground and background/bright foreground, private cursor
visibility 25 and alternate-screen 1049. Alternate exit restores saved cells and
cursor. Applications must sanitize untrusted text; escape handling is intentional
terminal behavior. A newly started service owns a fresh blank screen. It does
not recover its predecessor's screen history. Input reset does not erase output.
The [terminal library profile](terminal-userland.md) supplies the matching
`TERM=tunix` database entry for ncurses, Readline and zsh clients.

## Cursor shapes and blinking

The shell default is a blinking underscore, with 500-ms visible/hidden phases.
DECSCUSR (`CSI Ps SP q`) selects blinking block (0/1), steady block (2),
blinking underline (3), steady underline (4), blinking bar (5), or steady bar (6).
`CSI ? 25 h/l` controls visibility; `CSI ? 12 h/l` enables/disables blinking.
Unsupported styles are ignored. Alternate-screen exit restores the saved cursor
style, blinking and visibility; RIS (`ESC c`) restores the default screen/cursor.

`terminal-srv` owns timing and restarts the visible phase on output, movement or
style changes. It checks the clock in its existing owner loop; there is no new
polling frequency, per-terminal thread or kernel animation timer. A blink edge
sends a cursor-only update. Missed phases are skipped, and display contention
defers an animation frame to the next turn rather than terminating the service.

Both backends preserve canonical cells separately from the overlay. GOP draws
an underline on the bottom two scanlines, a two-pixel bar, or a reversed block
that preserves the character. VGA text mode substitutes `_`/`|` glyphs while
those cursors are visible and reverses attributes for a block. Hiding or moving
the cursor restores the original character and attributes. Hardware VGA cursor
and attribute blinking are disabled so steady shapes stay steady.

Terminfo exposes `Ss`/`Se` and a block `cvvis`, without changing `cnorm`'s
visibility-only meaning. The system Vim configuration requests a steady block
in normal mode, blinking underscore in insert/replace mode, and restores the
shell default on leaving the terminal. Per-user Vim settings may override it.

TU_TERMINAL_CELLS is a private command for the currently bound, authenticated
terminal service. It copies up to 64 packed 32-bit cells from the existing
message. The argument selects the first cell, the size counts whole-cell bytes,
and the token gives the cursor cell or the viewport cell count for a hidden
cursor. The readable field carries a validated
`TU_CURSOR_UNDERLINE/BLOCK/BAR` shape, independently of readiness messages.
The kernel validates all bounds and renders the
copied cells through the existing VGA/GOP backend, with no framebuffer mapping,
DMA authority or user pointer retained. The service sends dirty rows in chunks of up to 64 cells
and cursor changes. Submission is bounded and retries transient display contention
at most eight times for a row; failure ends the service rather than acknowledging
an uncertain display operation indefinitely. There is no atomic whole-frame swap.
The GOP backend repaints a cursor only when it moves or its underlying cell
changes; unchanged row submissions produce no pixel writes. Naturally aligned
32-bit framebuffer modes use one store per pixel, retaining byte stores for
24-bit/unaligned layouts. Framebuffer cache policy and service authority are
unchanged. `test-display-cells` checks cursor overlays, bounded repaint counts,
and pixel access boundaries under sanitizers.

The kernel retains boot/log/fatal rendering; fatal paths do not depend on the
service. Logs can overwrite terminal cells, and a subsequent service redraw can
overwrite ordinary logs. Diagnostic builds retain their separate fatal band and
do not run the interactive terminal service. Serial continues to receive the
original byte stream, including ANSI sequences, independently of cell rendering.

## Interactive top

On terminal stdin/stdout, bare `top` refreshes continuously. `q` quits, space
refreshes, `P` selects CPU sorting and `M` selects resident-memory sorting.
`-n` limits samples and `-d` sets the interval. Redirected output or `-b` keeps
batch mode. The current fixed viewport shows at most 21 process rows, with bounded
names. CPU percentages exclude IRQ time and use incarnation-matched samples.

Top saves termios, disables canonical processing and echo, retains ISIG and
uses VMIN=1 with timed poll. Normal exit and handled INT/TERM/HUP restore termios,
cursor visibility and the previous screen. TSTP restores these before stopping;
foreground resume re-enters screen mode. SIGKILL cannot run application cleanup;
service loss or failed terminal writes can prevent restoration. Top requires
foreground ownership to enter interactive mode. No kill/renice UI is provided.

`make test-terminal-screen` runs the production parser under ASan/UBSan, including
split commands, colors, cursor bounds, alternate screen, deterministic blink
deadlines and randomized bytes. `make test-display-cells` checks shape changes,
canonical-cell preservation and bounded repainting. `make test-vim` and
`make test-vim-uefi` additionally sample real VGA cells/GOP pixels for blinking,
steady and hidden block/underline/bar cursors over an existing glyph, then check
Vim startup and insert-mode cursor requests. Captures are deleted after parsing;
small `.cursor.json` records retain the observations.
`make test-top` and `make test-top-uefi` run sequential real keyboard/shell tests
for redraw, sort keys, suspension/resume, quit and interrupt. UEFI additionally
checks rendered framebuffer glyphs. Existing production observation tests continue
to exercise batch mode; terminal authority/restart tests remain in userspace tests.

Validation on the AMD development host passed the host suite and parser sanitizer
checks, BIOS keyboard/shell tests with `USER_TEST_CPU_PM=1`, and OVMF framebuffer
checks with `USER_TEST_CPU_PM=0`. OVMF also completed earlier native-PM runs, but
some repeated `cpu-pm=on` starts stalled in firmware before loading Tunix; the
cause remains unresolved. A transcript is retained in `build/stage4-ovmf-stall.log`.
The final functional logs are `build/stage4-{host,screen,top,top-uefi}.log`.
Production `test-process-info` also passed (`build/stage4-production.log`),
including batch tools and rejection of unauthorized cell submissions.
These results do not qualify new bare-metal behavior or display performance.

The 2026-11-14 cursor extension passed those host checks, BIOS/VGA and full-LTO
UEFI/GOP Vim runs, required MWAITX/AUTO/masked service profiles, USB shell tests
with both IOMMU vendors and the injected-NMI fatal-display test. Reports are in
`build/cursor-evidence`; physical N100 cursor validation was not part of this run.

## Viewport query

`ioctl(fd, TIOCGWINSZ, &size)` is backed by a copied TU_TERMINAL_SIZE request to
the signed terminal service. It reports the physical console grid (one 8×16 glyph per cell on RGB, 80×25 on VGA); pixel fields are zero. The
existing message layout is unchanged. The kernel validates reply size and nonzero
rows/columns before copyout. Background queries are read-only and do not signal
SIGTTOU. Nonterminal descriptors return ENOTTY, invalid destinations EFAULT,
and service-loss errors follow the existing broker lifecycle. Physical-console
TIOCSWINSZ remains unsupported. [PTY window metadata](pty.md) supports resize
and SIGWINCH independently of this fixed display.

See the [native display driver plan](display-driver-plan.md) for firmware
handoff, GPU ownership and the QEMU pixel baseline.
