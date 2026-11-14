# Userspace terminal screen

The signed terminal service owns the initial 80-column, 25-row ASCII screen,
ANSI parser, colors, cursor and one alternate screen. Normal application writes
still use terminal descriptors and existing direct/mediated transports. Line
processing precedes screen parsing. Output packets may split escape sequences;
parser state survives packets. Parameters (eight), numeric values and escape
length (64 bytes) are bounded. Unsupported commands are ignored. This is not a
complete VT100/xterm emulator: Unicode, resize, scrollback,
OSC commands and terminal query responses are not implemented.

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

TU_TERMINAL_CELLS is a private command for the currently bound, authenticated
terminal service. It copies at most 128 uint16 cells from the existing message;
argument selects the first cell, size is an even byte count and token selects a
cursor cell or 2000 for hidden. The kernel validates all bounds and renders the
copied cells through the existing VGA/GOP backend, with no framebuffer mapping,
DMA authority or user pointer retained. The service sends dirty rows (80 cells)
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
split commands, colors, cursor bounds, alternate screen and randomized bytes.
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

## Viewport query

`ioctl(fd, TIOCGWINSZ, &size)` is backed by a copied TU_TERMINAL_SIZE request to
the signed terminal service. It reports the Screen viewport (currently 25 rows,
80 columns), not firmware framebuffer resolution; pixel fields are zero. The
existing message layout is unchanged. The kernel validates reply size and nonzero
rows/columns before copyout. Background queries are read-only and do not signal
SIGTTOU. Nonterminal descriptors return ENOTTY, invalid destinations EFAULT,
and service-loss errors follow the existing broker lifecycle. Physical-console
TIOCSWINSZ remains unsupported. [PTY window metadata](pty.md) supports resize
and SIGWINCH independently of this fixed display.
