# Native Bash bring-up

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

Nonlocal jumps need both ordinary register restoration and CET shadow-stack
unwinding. A signal-handler jump also crosses kernel-owned saved signal frames;
userspace-only SSP adjustment would leave stale signal depth/context behind.
Design a validated native unwind contract before enabling that path. Preserve
same-thread shadow-stack bounds and trusted signal-state ownership; do not
weaken sigreturn validation or enable user WRSS to make longjmp work.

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

## Current status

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
and collation, have native guest tests. General scanf and CET-safe nonlocal jumps
remain pending; see [the libc contracts](userspace.md) for precise limits. Bash native
compilation and guest execution remain pending; neither the host audit nor
source preparation establishes native shell coverage.
