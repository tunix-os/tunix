# Native Bash bring-up

## Running the native shell

The reduced Bash 5.3 port now links as a static native ELF and runs in Tunix.
It uses Tunix libc, the native syscall ABI, native TLS and active CET shadow
stacks. It does not link glibc or execute through Linux emulation.

```sh
make run
make test-bash
make test-bash USER_TEST_CPUS=16
```

The default `BASH=1` builds the pinned source, embeds `/bin/bash` in the immutable root and
launches it from init with `--noprofile --norc -i`, PATH=/bin, HOME=/, TZ=UTC0 and
`tunix$ ` as the prompt. Type in the QEMU window: serial stdin is not PS/2 input.
The terminal provides Backspace/Ctrl-U editing and Ctrl-D EOF. Init reaps the
shell without respawning it. `make run BASH=0` selects the keyboard demo instead.
There is no general coreutils installation; external commands must exist in the
embedded namespace. Bash itself can execute nested `bash -c` commands.

The command suite covers functions, arithmetic/parameter expansion, loops/case,
globbing, cwd, exported variables, command substitution, pipes, here-documents,
descriptor redirection, external exec/status, traps, background wait, timed read,
and expected syntax/command/unsupported-feature failures. Interactive checks
inject real PS/2 keys, verify executed output on serial and VGA, and test EOF/reaping.

The deliberately reduced profile has these limits:

- No Readline, history, multibyte locales, NLS, job control, network redirections
  or process substitution. Terminal-generated signals/sessions remain absent.
- Files are immutable. Device redirection works; file creation and temporary-file
  operations fail EROFS. Here-documents up to 4096 bytes use a pipe; larger ones
  currently fail rather than creating a temporary file.
- Elapsed timing uses a shell-private monotonic helper. EPOCHSECONDS/EPOCHREALTIME
  are not provided, and printf's current/start wall-time requests (-1/-2) fail.
  Explicit timestamps format through the native UTC/C-locale calendar APIs.
- `read -t` uses select, including POSIX mode. Interactive TMOUT reports an error
  and exits because alarm timers are unavailable. No libc alarm/realtime stub is
  installed. Random fallback seeds are not a cryptographic entropy source.
- The static executable is ET_EXEC, not PIE. Existing exec argument/environment
  limits apply. This is a source port, not a glibc ABI or full POSIX implementation.

## Scope and milestones

Build a static native Bash using Tunix's libc and syscall ABI. This is a source
port, not a Linux binary compatibility layer or a wholesale glibc replacement.
Keep the existing pthread, TLS, loader, wait and CET contracts. Select portable
upstream implementations where useful and retain their licenses and provenance.

1. **Audit and reproducible sources.** Pin Bash and official patches; inventory
   headers, linked symbols and runtime semantics. A host build is an inventory
   aid only. Native configure probes must use Tunix headers, startup and libraries.
2. **Libc foundation.** Add allocation, buffered stdio, strings, conversions,
   sorting, C locale, environment and nonlocal jumps. Test error/overflow and
   page boundaries, concurrent use, fork repair, signals and CET, before relying
   on the shell to exercise them. Add C compilation without host header leakage.
3. **Noninteractive shell.** Embed `/bin/bash`; validate `-c`, builtins, variables,
   control flow, external execution, pipelines, command substitution, exit status,
   signal handling and descriptor ownership. Keep scripts and small helper
   programs in the immutable embedded root. Configure unsupported features out
   or return their real errors; never supply success-only compatibility stubs.
4. **Basic interactive shell.** Connect the existing terminal, initially without
   Readline or job control. Exercise actual PS/2 input, EOF, prompts, commands
   and child reaping. Preserve existing keyboard and process regression coverage.
5. **Qualification and follow-up.** Document the supported subset and run native
   KVM regression/production builds. Record writable storage, Readline/history,
   sessions and job control as separate follow-up work. A persistent filesystem
   is not part of this initial shell task.

The first shell is deliberately small: minimal configuration, no multibyte
locale support, NLS, Readline, history, job control, network redirections or
process substitution. C/POSIX locale support must be accurate within its scope.
Ordinary pipes and command substitution do not require a disk filesystem.
File redirection that creates files and here-documents requiring temporary files
remain constrained by the immutable VFS until an appropriate backing is added.

## Audit findings

The initial reference is Bash 5.3 with official patches 001–020, recorded by
URL and SHA-256 in `ports/bash/upstream.json`. `make bash-source` prepares a
verified source tree under BUILD_DIR. Upstream Bash is GPLv3-or-later; preserve
its COPYING and source notices. musl 1.2.6 is a candidate source for selected
portable libc routines (MIT, with individual-file exceptions); imports must
include COPYRIGHT and identify local changes. No musl pthread, Linux syscall
or dynamic-loader implementation is to replace Tunix's corresponding runtime.

A host minimal build exposed allocation, stdio/formatting, string/ctype,
conversion/sorting, locale, environment, account lookup and nonlocal jumps as
major missing libc groups. Host feature detection also pulled in optional
multibyte/dynamic-loading facilities: its config.h is **not** a native port
configuration. The final inventory comes from native compile/link probes and
running the shell in Tunix.

Existing kernel building blocks include fork/exec/wait, signals, pipes,
poll/select, descriptor duplication, directory traversal, credentials and
limits. The initial native port must account for:

- Immutable files and no pathname mutation or symlinks.
- Monotonic time only; do not report boot-relative time as CLOCK_REALTIME.
- No sessions, foreground process groups or terminal-generated job-control
  signals. Disabling Bash job control does not implement those kernel semantics.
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

Source pinning and initial host symbol audit are complete. The first libc slice
imports 19 unmodified musl string routines, with private alias declarations and
native public headers. Its C compilation excludes host libc headers and inherits
the userspace ISA, CET, PIE and forced-FXSAVE policy. Four-CPU native KVM passed
the full userspace suite, including unsigned-byte comparisons, copy/padding,
substring searches and guarded-page string tests. The required serial marker is
`userspace: libc string boundaries passed`.

General allocation is now implemented with adapted musl mallocng and native
mmap/locking/fork hooks. Guest coverage includes overflow, zeroing, resize
preservation, alignment, cross-thread frees and fork under allocation contention.
The full userspace suite passed with four and sixteen CPUs and with forced
FXSAVE on four CPUs. Allocator disassembly includes BLSI, TZCNT and LZCNT; no
allocator throughput improvement has yet been measured.
See the allocation contract in [userspace.md](userspace.md).

Native buffered stdio now implements byte/line I/O, buffering, positions,
EOF/error state, descriptor ownership, exit flushing and stream fork recovery.
Its guest tests cover files and pipes, flush retries, and concurrent stream use.
The complete userspace suite passed on four/sixteen CPUs and with forced FXSAVE;
a production build reached ring 3 and the keyboard prompt. The PS/2/VGA keyboard
suite also passed. The VFS now accepts creation/truncation flags on existing
devices while preserving exclusive-create errors and immutable regular files.
Formatted output and integer conversions now pass guest boundary/concurrency
tests and a 32,054-case host formatter comparison. Four-/sixteen-CPU,
forced-FXSAVE and production guest checks passed. Floating-point parsing now
passes 32,340 host differential cases, including all four rounding modes.
Environment ownership, mutation and fork recovery, plus C/POSIX locale selection
and collation, have native guest tests. CET-aware setjmp/longjmp and signal-aware
variants now pass deep/repeated/nested-signal, cross-thread rejection and fork
coverage. Sorting/search and initial account, sleep, terminal-name and abort
helpers also pass native guest tests. General scanf remains pending; see [the libc contracts](userspace.md) for precise
limits. Required native Bash paths now compile, link and execute. Host audit and
source preparation alone are not counted as native shell coverage.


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

### Earlier bring-up notes

The following notes record dependencies resolved before the runnable profile.

### Terminal adaptation follow-up

Patch 0005 adapts Bash's one-character input helper to the supported termios
controls. Tunix has no ISIG, NL-to-CR input conversion, or serial parity controls;
its console already passes eight-bit input. Supported termios constants are now
also macros so upstream `#ifdef OPOST`/`ONLCR` checks select existing behavior.
No terminal signal or job-control support is implied.

The patch also corrects Bash's fallback gethostname declaration and a one-byte
out-of-bounds write. Without a hostname provider Bash still reports `unknown`;
short buffers now fail with ENAMETOOLONG without writing outside the buffer.
This is a Bash-local fallback, not a new libc system-identity API.

`make test-bash-support` compiles the actual native Bash terminal/OS helper objects
and links only their pure helper sections into a hosted harness. It checks input
and output flags, no-echo/eight-bit behavior and hostname buffer boundaries.
It does not execute a native ELF or establish guest shell coverage. The separate
four-CPU `make test-keyboard` regression passed PS/2, VGA, canonical/raw input and
reader lifecycle checks. Native configuration and the updated compile inventory
are in `build/ports/bash-terminal-{configure,inventory}.log`; the terminal and
hostname objects compiled at this point; the remaining dependencies were resolved
by calendar APIs and the explicit runtime profile above.

### Calendar conversion follow-up

Native libc now supplies UTC calendar conversion, normalized timegm/mktime,
thread-local gmtime/localtime, difftime and C-locale strftime using selected musl
arithmetic. See docs/userspace.md for the deliberately UTC-only TZ contract.
This resolves the calendar types/conversion/formatting dependency independently
of a current wall clock. No uptime is exposed as calendar time, and no successful
alarm or wall-clock stub has been added.

Validation: `make test-libc-time` passed 30,031 host comparisons and formatting
bounds; full userspace tests passed on four and sixteen CPUs and with forced
FXSAVE. Logs are retained under `build/ports/calendar-*`. The updated native
compile inventory is `build/ports/calendar-inventory.log`; this inventory led to the explicit runtime adaptations described above.
Calendar qualification also passed production ring-3/keytest and GPR checks.
Subsequent native shell execution is covered by the Bash-specific tests above.

## Follow-up work

The five-stage minimal-shell bring-up is implemented. Expansion beyond this
profile should add actual wall-clock acquisition and alarm semantics, writable
anonymous temporary backing, broader utilities and script files, and eventually
sessions/foreground groups/terminal signals before enabling job control or
Readline/history. Persistent filesystems remain a separate user-directed task.
General scanf, non-UTC timezones and fuller locale/standards conformance are libc
follow-ups, not hidden prerequisites for the current shell.

## Validation results

The native command suite passed on four and sixteen KVM CPUs. The four-CPU
forced-FXSAVE build also passed the complete userspace and Bash suites. Fresh
build directories passed `make test-bash`, including PS/2 typing, Backspace,
executed command output, VGA rendering, Ctrl-D and init reaping. The production
SELF_TESTS=0/SCHED_DEBUG=0 build passed the same interactive checks. Kernel GPR
checks and the full host suite passed. ELF inspection confirms a static ET_EXEC
with SHSTK property, native TLS and no interpreter segment.

Logs are under `build/ports/bash-target-test.log`, `bash-16cpu-test.log`,
`bash-fxsave-test.log`, `bash-production-test.log` and `bash-all-host.log`.
These are functional VM results, not hardware throughput measurements. The
upstream build environment strips inherited MAKEFLAGS/MAKEOVERRIDES so Tunix's
BUILD_DIR cannot override Bash's unrelated recursive-build variable.
