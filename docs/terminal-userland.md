# Terminal libraries and zsh {#terminal_userland}

The disk userland uses native source ports of ncurses 6.6, GNU Readline 8.3,
GNU bc/dc 1.08.1 and zsh 5.9.2. Recipes pin release archives and ordered patches;
licenses and manuals accompany the installed files. Libraries and shell modules
use `/usr/lib`, headers `/usr/include`, and functions/data `/usr/share`.
They share Tunix's libc, CET, compiler ISA baseline and optional GCC LTO.

`make demo` includes these packages and starts `/usr/bin/zsh` in TVVT after login. `/bin/sh` remains
BusyBox for scripts; the embedded boot/recovery image remains independent of
ports. Missing zsh falls back to BusyBox, including `/recovery/bin/sh` when the
disk root lacks a bootstrap shell. Explicit Bash builds retain their selection.

`/etc/zsh/zshrc` supplies the prompt, Emacs editing, upstream completion and
bounded on-disk history; users can override it in `~/.zshrc`.
The first login runs the normal completion audit and saves a versioned dump
in the user's home. Later logins reuse the dump for the stock completion
paths while it remains current. That cache is refreshed when the completion
directories, system startup file or package database change. Custom function
paths use the regular `compinit` audit.

The default prompt is `user@hostname:cwd$ `, with bright green user/hostname,
bright cyan full working directory, and white `:` and `$`. It uses the existing
basic palette plus bold, with Zsh prompt escapes tracking display width.
`/etc/zsh/aliases` supplies `ls='ls --color=auto'` and `u='cd ..'`.
For `TERM=tunix`, the profile defaults `COLORTERM=tunix` so GNU tools recognize
color support; it does not advertise truecolor or extra terminal capabilities.

## Terminal contract

`TERM=tunix` describes terminal-srv's UTF-8 console, sized through TIOCGWINSZ. The package uses
the host `tic` to compile the explicit `ports/ncurses/tunix.ti` entry;
target generators never execute on the build host. The upstream xterm,
xterm-color and xterm-256color entries are also installed for applications inside
Vim's libvterm emulator. The physical console does not inherit those capabilities.
Its supported operations include eight colors, bold/reverse, cursor
movement/save/restore, erase, insert/delete characters and lines, scrolling
regions, alternate screen and cursor visibility. Unsupported graphical character
sets, mouse reporting and resize are not advertised. See
[screen ownership](terminal-screen.md) for the service/display boundary.

The ncurses port supplies wide headers under `/usr/include/ncursesw` and
distinct wide library SONAMEs. It shares the existing `ncurses` terminfo data.
The build uses the ordinary color-pair ABI. Htop selects C.UTF-8 from the
terminal session's locale for Unicode text. The PTY transports UTF-8 bytes
between applications and terminal clients. [Ncurses build options](https://invisible-island.net/ncurses/INSTALL.html)

Keyboard interpretation stays in input-srv for both PS/2-only and USB builds.
Line processing, echo, termios state
and screen parsing stay in terminal-srv. Ordinary clients use the existing
[shared terminal dispatch](terminal-direct.md); configuration and foreground
authority retain kernel admission. No per-client helper thread or polling timer
is added by these ports.

In addition to canonical editing and basic noncanonical input, the console
supports IGNCR, INLCR, ISTRIP, IEXTEN/VLNEXT quoting and ECHOCTL. `cfmakeraw`
prepares byte-transparent input/output without a syscall; the `cfget*speed` and
`cfset*speed` helpers also work entirely in libc. Virtual-console framing/speed
metadata round-trips through tcsetattr/tcgetattr; it does not program a UART or
throttle throughput. `tcdrain` orders a service drain before its reply.

Canonical input holds up to 4,096 bytes including the delimiter, matching
[Linux's line discipline](https://github.com/torvalds/linux/blob/v6.12/drivers/tty/n_tty.c).
Noncanonical admission reserves one byte for a subsequent canonical delimiter.
Long line erases stream their echo through the ordinary output path.
Noncanonical VMIN remains 0 or 1 and VTIME remains zero. Libraries can use
poll/select for deadlines. Serial parity/break modes and software flow control
remain unsupported. [PTYs](pty.md) support independent window metadata and
SIGWINCH; resizing the physical viewport remains unsupported. Invalid tcsetattr
flags/values fail with EINVAL; tcflow and physical-console TIOCSWINSZ return ENOTSUP.
These are explicit limits, not a claim of complete POSIX terminal support.

## Port adaptations

Readline uses native termios without requiring a blanket `_POSIX_VERSION`
conformance claim. Ncurses supplies curses, tinfo, panel, menu and form libraries,
with static/shared variants and target pkg-config metadata. This initial library
profile uses the C/POSIX single-byte locale. Ncurses command-line programs are not installed.
Both libraries retain their upstream UI ownership rules: serialize a process's
Readline/curses calls even when its background work uses other threads.

Zsh requests eager RTLD_NOW from the native ELF loader for modules and uses the
existing kernel sessions, signals and foreground groups for jobs. A private adapter maps its two dense
limit slots to Tunix's sparse stack/process limits, preserving the public native
ABI. History uses upstream link-based locking by default. The optional
`HIST_FCNTL_LOCK` setting and `zsystem flock` use native file record locks.

Login-name initialization falls back to the credential-derived
username when login accounting is unavailable. Unsupported optional facilities,
including the general libm math-function module, the zsh socket module, the optional zsh PTY module,
login watching, legacy TCP/FTP helpers and sync builtins, are omitted;
ordinary shell arithmetic includes native pow/fmod. No kernel API is fabricated
to satisfy a configure probe.

Command substitution, ordinary pipes and temporary-file substitution `=(...)`
use native descriptors/files. Streaming substitutions `<(...)` and `>(...)`
use inherited pipe endpoints through native `/dev/fd`.

Supporting libc additions include musl-derived string scanf and scalar FMA-capable
pow/fmod, reproducible noncryptographic rand/random APIs, temporary names/directories
and system(). Cryptographic randomness remains the separate Fortuna-backed
getrandom/arc4random implementation. PRNG state is process-wide with native
userspace locks and fork repair. `system` shares only its signal-disposition
restoration lease; concurrent shell executions and waits do not serialize.

## Build and validation

```
make -j32 port-build PORT=zsh
make -j32 test-terminal-tools
make -j32 test-terminal-tools-uefi
make -j32 test-libc-scan test-libc-math test-terminal-screen
```

Select host-appropriate parallelism. Run VMs sequentially. The terminal fixture
uses real emulated keyboard reports to exercise shared-library startup, terminfo,
Readline editing/history, curses input/color/restoration, bc arithmetic and zsh
editing/completion/job control. Host scanner and math differential tests check
against independent Linux libc/libm implementations; those host libraries never
enter target binaries. Runtime/dispatch changes also require the normal native
userspace and hardware-helper/AUTO/masked service regression profiles.

The Ryzen/KVM qualification covers BIOS and UEFI with development flags and with
`SELF_TESTS=0 SCHED_DEBUG=0 USER_LTO=1 KERNEL_LTO=1`. Both display paths pass real
keyboard, editing, suspend/resume and color checks. Native userspace, SDK,
GNU utilities, BusyBox/Bash, USB shells with Intel/AMD IOMMU emulation and
required MWAITX/AUTO/masked service profiles also pass. These are functional VM
results, not physical N100 or throughput qualification.
