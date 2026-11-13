# Native Bash port

## Running the native shell

The reduced Bash 5.3 port links as a static native ELF and runs in Tunix.
It uses Tunix libc, the native syscall ABI, native TLS and active CET shadow
stacks. It does not link glibc or execute through Linux emulation.

```sh
make run BASH=1
make test-bash
make test-bash USER_TEST_CPUS=16
```

The explicit `BASH=1` profile builds the pinned source, embeds `/bin/bash` in the immutable root and
launches it from init with `--noprofile --norc -i`, PATH=/bin, HOME=/, TZ=UTC0 and
`tunix$ ` as the prompt. Type in the QEMU window: serial stdin is not PS/2 input.
The terminal provides Backspace/Ctrl-U editing and Ctrl-D EOF. Init reaps the
shell without respawning it. `make run BASH=0` selects the keyboard demo instead.
The BusyBox bootstrap profile supplies the reviewed embedded command suite; the
separate Bash regression profile retains its smaller embedded namespace. Disk-root
[terminal userland](terminal-userland.md) starts zsh when installed. Bash itself can execute nested `bash -c` commands.

The command suite covers functions, arithmetic/parameter expansion, loops/case,
globbing, cwd, exported variables, command substitution, pipes, here-documents,
descriptor redirection, external exec/status, traps, background wait, timed read,
and expected syntax/command/unsupported-feature failures. Interactive checks
inject real PS/2 keys, verify executed output on serial and VGA, and test EOF/reaping.

The deliberately reduced profile has these limits:

- No Readline, history, multibyte locales, NLS, job control, network redirections
  or process substitution in this profile. The kernel supports terminal signals
  and sessions; enabling Bash job control is separate port work.
- The legacy regression root is immutable; a packaged Bash on ext2 can create
  and redirect regular files. Its reduced temporary-file helpers still fail
  EROFS. Here-documents up to 4096 bytes use a pipe; larger ones currently fail
  rather than creating a temporary file.
- Elapsed timing uses a shell-private monotonic helper. EPOCHSECONDS/EPOCHREALTIME
  are not provided, and printf's current/start wall-time requests (-1/-2) fail.
  Explicit timestamps format through the native UTC/C-locale calendar APIs.
  The private helper is compiled independently of configure finding libc's
  realtime `gettimeofday`; the two functions retain separate clock contracts.
- `read -t` uses select, including POSIX mode. Interactive TMOUT uses the process-wide SIGALRM timer. Random fallback seeds are not a cryptographic entropy source.
- The executable is static PIE, with userspace IFUNC startup. Existing exec argument/environment
  limits apply. This is a source port, not a glibc ABI or full POSIX implementation.

## Sources and port constraints

The source pin is Bash 5.3 with official patches 001–020, recorded by
URL and SHA-256 in `ports/bash/upstream.json`. `make bash-source` prepares a
verified source tree under BUILD_DIR. Upstream Bash is GPLv3-or-later; preserve
its COPYING and source notices. Selected libc routines are imported from musl 1.2.6 (MIT, with individual-file
exceptions); imports must
include COPYRIGHT and identify local changes. No musl pthread, Linux syscall
or dynamic-loader implementation is to replace Tunix's corresponding runtime.

Existing kernel building blocks include fork/exec/wait, signals, pipes,
poll/select, descriptor duplication, directory traversal, credentials and
limits. The port observes these constraints:

- The default Bash regression image has an immutable root. Writable ext2 and
  symlinks are available with an explicit disk-root profile.
- Bash uses its private monotonic elapsed-time helper; its wall-time features
  remain disabled despite the kernel's RTC-backed CLOCK_REALTIME support.
- The reduced Bash build disables job control. Kernel sessions, foreground
  process groups and terminal-generated signals are implemented and exercised
  by BusyBox.
- Bounded argument/environment transfer (currently 64 strings and 8192 bytes).
- Explicit TLS errno, atfork ordering and active shadow stacks.

## Runtime ownership and architecture requirements

Allocation and stdio need a documented lock order integrated with libc fork
hooks. Child repair must reset vanished owners without destroying the caller's
state; exit must flush buffered streams. Do not duplicate or bypass the existing
thread registry, atfork or termination machinery.

Nonlocal jumps restore ordinary registers and CET shadow-stack position through
one validated native kernel operation. A signal-handler jump also retires crossed
kernel-owned signal frames; userspace-only SSP adjustment would leave stale
signal depth/context behind. Keep same-thread shadow-stack bounds and trusted
signal-state ownership; do not weaken sigreturn validation or enable user WRSS.
The contract and limitations are recorded in [userspace.md](userspace.md).

x86-64-v3 is a compiler baseline, **not an instruction-set ceiling**. Use BMI,
AVX2 and newer extensions where useful, with optional features gated by CPU
capability and enabled OS state. Execution qualification remains necessary for
userspace hardware waits. Preserve measured MWAITX synchronization paths and
XSAVEOPT/XSAVEC state handling; neither is implied by the v3 compiler setting.
Keep kernel/IRQ GPR-only rules intact and retain the forced-FXSAVE libc fallback.

Before selecting optimized string/memory paths, compare small and large sizes,
alignments, overlap where permitted, and page-boundary inputs against scalar
implementations. Verify inaccessible adjacent pages never get touched. Retain
raw measurements under BUILD_DIR, distinguish host and guest results, and do
not infer performance from instruction availability alone.

## Libc foundation

The native port uses selected musl string routines, adapted mallocng, buffered
stdio/formatting, integer/floating conversions, sorting, C/POSIX locale,
environment ownership, UTC calendar APIs and native CET-aware nonlocal jumps.
C compilation excludes host libc headers and uses the userspace ISA/state policy.
Musl imports retain provenance and copyright; tunix owns syscall, TLS, pthread,
loader and fork integration. [Userspace contracts](userspace.md) define behavior,
limits and regression markers. String scanf and realtime clocks are implemented; stream formatted input and
fuller locale support remain separate follow-ups.

## Native build contracts

`make native-libc` produces the native archive. `make bash-configure` and
`make bash-build` use tools/native-cc.py with native headers/CRT and the actual
userspace CPU flags. Upstream warnings remain visible; missing declarations
remain errors. Host-only generators use host GCC with GNU C11. No native configure
probe executes on the build host. Runtime cache answers have corresponding guest
tests; unsupported host /dev detection is disabled.

The wrapper resolves port static archives explicitly under BUILD_DIR and rejects
unavailable -l dependencies. libc and compiler libgcc are the only implicit target
libraries. Bash's environment override is disabled in favor of native libc, and
native allocating getcwd avoids an incompatible upstream replacement.

Source trees retain their upstream/local-patch identity. Build objects are cleaned
when that identity, native flags, headers, configuration or compiler wrappers
change, preventing reuse across forced-FXSAVE and ordinary builds. Only the Bash
executable target is built; host documentation converters are unnecessary.
`BASH=1` strips debug sections from the embedded copy, preserving the ELF loader
and SHSTK properties. The full debug executable stays in ports/bash-native-build.

### Terminal adaptations

The terminal patch adapts Bash's one-character input helper to the supported termios
controls. The native console supports ISIG and input translation, but rejects
serial parity controls; its default input is eight-bit clean. Supported termios constants are now
also macros so upstream `#ifdef OPOST`/`ONLCR` checks select existing behavior.
No terminal signal or job-control support is implied.

The patch also corrects Bash's fallback gethostname declaration and a one-byte
out-of-bounds write. Without a hostname provider Bash still reports `unknown`;
short buffers now fail with ENAMETOOLONG without writing outside the buffer.
This is a Bash-local fallback, not a new libc system-identity API.

`make test-bash-support` compiles the actual native Bash terminal/OS helper objects
and links only their pure helper sections into a hosted harness. It checks input
and output flags, no-echo/eight-bit behavior and hostname buffer boundaries.
It does not execute a native ELF or establish guest shell coverage.

## Follow-up work

Expansion beyond this profile should use the implemented wall-clock/timer APIs, writable
anonymous temporary backing, broader utilities and script files, and eventually
the existing sessions/foreground/terminal APIs when enabling Bash job control or
Readline/history. Persistent FAT32/ext2 filesystems already exist; the reduced
temporary-file helpers are a port limitation.
Stream formatted input, non-UTC timezones and fuller locale/standards conformance are libc
follow-ups, not hidden prerequisites for the current shell.

## Validation

`make test-bash` checks native commands, PS/2 editing, serial/VGA output, EOF and
reaping. Retain full userspace, forced-FXSAVE and production SELF_TESTS=0 profiles
when libc/ABI changes. Host formatter/scanner/calendar/support harnesses exercise
production routines but do not establish native shell execution by themselves.
ELF inspection must retain native TLS, SHSTK and the static-PIE/IFUNC contract.

The upstream build environment strips inherited MAKEFLAGS/MAKEOVERRIDES so
Tunix's BUILD_DIR cannot override Bash's unrelated recursive-build variable.

The native patch set explicitly selects `builtins/getopt.h` for generated
`getopts` source, preventing libc's public header from shadowing Bash's private
parser declarations in out-of-tree builds. CPU options come from the common
[userspace ISA policy](userspace.md#build-and-boot), including native port rebuilds.
