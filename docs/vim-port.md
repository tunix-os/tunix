# Native Vim {#vim_port}

`make demo` installs terminal Vim 9.2 under `/usr/bin`, alongside `ex`, `view`,
`vimdiff`, `vimtutor` and the native `xxd` helper. The recipe pins the upstream
[source archive](https://www.vim.org/download.php) by SHA-256 and records local
patches; its license is installed under `/usr/share/licenses/vim`. BusyBox in
the embedded recovery image remains independent of Vim and its shared libraries.

## Editing and runtime

The normal-feature profile includes Vimscript/Vim9, syntax highlighting,
filetype/indent plugins, regex search/substitution, splits, internal diff,
registers, swap recovery and persistent undo. Runtime files, help and shipped
help tags live in `/usr/share/vim/vim92`. The build does not execute target Vim
to regenerate tags on Linux. `/etc/vim/vimrc` uses upstream editing defaults,
with mouse reporting and truecolor disabled for the native terminal;
`~/.vimrc` loads afterward. Swap, backup and undo behavior retain upstream
semantics. Persistent undo is available but opt-in through Vim settings.

Ordinary terminal I/O uses libc's existing process-bound shared dispatch.
Input-srv interprets keyboard reports; terminal-srv owns termios and screen
operations. Vim itself interprets editing keys, modes and display updates.
Configuration, foreground authority and blocked waits retain existing kernel
admission. No editor-specific kernel API, service or polling thread is added.
See [terminal libraries and limits](terminal-userland.md) and
[direct terminal transport](terminal-direct.md).

The display remains an 80x25 ASCII viewport with eight colors. Vim can manipulate
UTF-8 text internally; full Unicode glyph rendering, resize and mouse input are
not supplied by this port. GUI, external language interpreters, NetBeans,
pathname-socket remote control, channel/job APIs and the PTY-dependent `:terminal`
are disabled. Ordinary shell escapes and pipe filters remain available.

## Native adaptations

The ports framework's `configure-in-tree` profile makes a private writable source
copy; the checksummed prepared tree remains immutable. Host shell/build tools
produce configuration and path data. Native Vim and xxd execute only in Tunix. Installed copies omit debug sections
to stay below native image-size quotas; the private build retains unstripped
executables with symbols in development and LTO profiles.
Cross-configure answers describe Tunix rather than the development host.

The source patch guards the unsupported `RLIMIT_DATA` query, selects the system
vimrc path, and uses RTLD_NOW for native `libcall` loading. Existing stack limits,
ACLs, signals, filesystem and loader interfaces retain their native semantics.
Public errno names are preprocessor constants with unchanged ABI values, so
upstream EINTR checks select the correct interrupted-I/O handling.

Libc now supplies selected double-precision elementary math from musl 1.2.6,
including the upstream Arm/Sun routines and x86 scalar square root. Their source
notices and hashes are retained under `userspace/libc/upstream/musl`. Compiler ISA
and FMA policy and existing memory IFUNC dispatch remain intact. This is not a
complete float/long-double libm or a promise of errno-based math error reporting;
IEEE-754 results and exceptions follow the imported implementations.

## Build and test

```
make -j32 port-build PORT=vim
make -j32 test-vim
make -j32 test-vim-uefi
make -j32 test-libc-math test-ports
```

Use host-appropriate parallelism and run VMs sequentially. The native fixture
checks scripted edits, syntax/runtime/help, Vim9, loader calls, persistent undo
and swap recovery after SIGKILL. Real keyboard input covers insert/navigation,
undo/redo, suspend/resume, shell escape, save and terminal restoration. Display
checks inspect VGA cells or GOP glyph/color pixels and delete captures after
retaining concise JSON evidence. The 50,000-line substitution/save workload
records guest wall time; functional, unpinned timings are not cross-OS benchmarks.
The GOP backend avoids repainting an unchanged cursor for each row and uses
aligned 32-bit pixel stores where possible; packed/unaligned modes retain byte
stores. The service boundary and framebuffer mapping policy are unchanged.
Qualify both development and `SELF_TESTS=0 SCHED_DEBUG=0 USER_LTO=1 KERNEL_LTO=1`
profiles. Changes to libc/runtime also require native userspace/SDK, terminal and
required hardware/AUTO/masked service regressions.

The Ryzen 9950X/KVM production qualification used two guest CPUs and a 1-GiB
guest with the default buffered ext2/AHCI path. Representative unpinned samples:

| Display | 50,000-line substitution + Vim write | 40 forced full redraws |
| --- | ---: | ---: |
| VGA | 37.1 ms | 329 ms |
| GOP | 37.8 ms | 1730 ms |

These observations include native startup for the batch job and are not a
Linux/FreeBSD comparison. GOP remains limited by the uncached software
framebuffer; ordinary edits update a much smaller region than `:redraw!`.
Instrumented runs also confirm shared terminal reads/writes from inside Vim;
production libc disables these counters, so zero production counts do not
indicate mediated I/O.
