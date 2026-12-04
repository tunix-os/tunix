# Native BusyBox port

Normal init launches BusyBox `sh`, with 28 reviewed
applet names installed alongside `/bin/busybox`. The result is a static x86-64
static PIE with CET shadow stacks, no unresolved symbols and no host libraries.
Init retains signed service authority; the ordinary shell child receives none.

| Build selection | Interactive program |
| --- | --- |
| Default `make run` or `make run-uefi` | BusyBox shell |
| `BASH=1` | Bash profile |
| `BUSYBOX=0` | Keytest when Bash is not selected |
| Explicit legacy `BASH=0` | Keytest unless `BUSYBOX=1` is supplied |

Selecting both shells is a build error.

## Source and build

`busybox/` is the maintained Git submodule on `tunix_1_36`, based on upstream
1.36.1. Source changes live in the fork; there is no tarball or patch series.
The superproject pins a commit. Local commits are allowed during development;
publish tested fork commits before publishing a superproject reference to them.

Run `make busybox-source` to check the checkout and print its path, or
`make busybox-build` to build the port. The build never changes branches or pulls.
`ports/busybox/config` is the reviewed native configuration. Host generators
use HOSTCC; target compilation uses `tools/native-cc.py`, native headers/libc,
the existing x86-64-v3 flags and CET. The supported hardware minimum is the
common Intel Tiger Lake / AMD Zen 3 feature baseline, including mandatory kernel
and userspace CET shadow stacks, INVPCID and PKU.

`-march=x86-64-v3` is the
compiler instruction target, not the complete hardware admission policy; it does
not lower the supported minimum to Skylake / Zen 1. RDPID is part of the intended
minimum, but is not yet checked by the current CPU admission mask.
The wrapper handles partial links without
startup/libc injection and places startup before archives at executable links.

All generated files stay under BUILD_DIR. Upstream output is in
`ports/busybox-native-build/`; the validated ELF is copied to
`userspace/busybox.elf`. `tunix-build.json` retains the fork revision, local diff,
configuration and ELF hashes. The driver fingerprints the fork's tracked/untracked source, native headers,
libc archive, startup, flags, wrapper, linker script, configuration, applet manifest
and tool versions. Matching inputs plus an unchanged ELF hash reuse the artifact.

Changed inputs trigger a clean upstream build because upstream dependencies do
not track the wrapper's implicit inputs. Publication replaces the completed ELF
only after validation; the build remains serialized by its per-directory lock.
It fixes locale/timezone and SOURCE_DATE_EPOCH from the source commit. Repeated
clean builds in the same directory produced identical ELF hashes. This does not
claim reproducibility across compiler versions or absolute build paths.

The build checks the exact applet table in `ports/busybox/applets`, static/CET
ELF properties and absence of unresolved symbols. Native execution is checked
separately by `test-busybox`.
Upstream licensing and notices remain in the submodule's LICENSE and sources.

## Port boundaries

FEATURE_INET defaults on in the fork. Turning it off guards Internet headers,
address declarations and socket wrappers, excludes resolver/connection objects,
and disables the networking menu. Networking-enabled Linux builds remain tested.
Other applets outside that menu can have network dependencies: this option is
not a promise that arbitrary Linux configurations work without Internet APIs.

TUNIX_NATIVE selects the reviewed support-library closure. Unused Linux procfs,
terminal-management, UUID, chroot, vfork and time-setting helpers are excluded.
The regular library selection remains unchanged when the option is off.

The selected names are `[`, ash, cat, chmod, chown, cp, echo, env, false, grep,
head, kill, less, ln, ls, mkdir, mv, printf, pwd, rm, rmdir, sed, sh, tail, test, touch,
true and wc.

Ash uses normal PATH lookup and fork/exec, with internal globbing
and canonical terminal input. Plain executable scripts fall back to `/bin/sh`;
BusyBox's own re-exec path is `/bin/busybox`, since `/proc/self/exe` is unavailable.
The native profile enables job control through a signed
userspace line discipline and kernel foreground/signal authority; the disposable
fixture exercises Ctrl-C/Ctrl-Z, jobs/bg/fg, pipelines and terminal-mode restoration.
A TUNIX_NATIVE-only ash change saves stopped-job termios and restores it on fg,
while restoring shell modes on stop/signal. Fancy line editing, networking and
standalone applet lookup remain disabled.

`ulimit -s` exposes stack limits in KiB (`-S` soft, `-H` hard);
`ulimit -u` exposes the native creation-UID task limit. `ulimit -a` lists these
supported classes. Bare `ulimit`/file-size limits and other unsupported classes
fail explicitly. `times` remains disabled in this shell port.

Special-node
copying also fails explicitly. Root-only passwd/group descriptions are not an
account database; filesystem credentials and numeric ownership still apply.

Native libc now provides:

- Single-evaluation byte swapping/endian conversion and 32:32 device-number helpers
  matching Tunix devfs, rather than Linux's device-number encoding.
- Standard stream/exit constants, path defaults and portable header declarations.
- Mutable basename/dirname (multiple leading slashes collapse to `/` for all-slash
  inputs), with `.` for empty/null paths.
- POSIX short-option getopt, clustered options, `--`, required arguments and
  diagnostics; plus `optind=0` reset and attached optional arguments (`::`). It
  stops at the first operand without permuting argv. It is process-global and
  not reentrant. Long options and GNU operand permutation remain future work.
- Allocating asprintf/vasprintf, with copied va_lists, checked allocation length,
  null output on failure and cleanup on formatting failure.

- execv/execvp with PATH search, permission-error precedence and ENOEXEC shell
  fallback under the shared exec argument budget.
- lstat, checked utimes, exclusive mode-0600 mkstemp, dprintf/vdprintf and assertions.
- Root group lookup and ctime/ctime_r using the existing UTC-only calendar policy.
- Musl 1.2.6 fnmatch, POSIX regex and string token helpers. Matching uses the
  C/POSIX byte locale and ASCII character classes/case folding, not Unicode
  character decoding. Imported algorithms retain their license and source hashes.

Path constants do not create nodes. No resolver, Linux syscall shim, setuid
BusyBox or ambient kernel authority is introduced. Terminal-service authority
comes only from its separate compiled signed-role policy.

## Validation

| Test target | Coverage |
| --- | --- |
| `make test-libc-endian` | Native-header pure conversion tests on the host. |
| `make test-libc-port` | Production helpers under ASan/UBSan, including path/device encoding, option errors/resets/end markers and allocated formatting. |
| `make test-native-cc` | Actual partial links, main in a static archive, CET and rejection of an unavailable host library; it never executes a native ELF on Linux. |
| `make test-busybox-host` | Linux-host native-profile and Internet-enabled normal-library builds, command dispatch/status, binary stdin copying, missing files and hostname. These binaries use host libc and are not evidence of native applet execution. |
| `make -j4 test-bash` | KVM native libc/fork/CET and Bash regression, PS/2 editing, display and EOF/reaping. The init self-tests also run the shared port-helper test against actual Tunix libc and print `userspace: native port libc helpers passed`. |
| `make test-libc-pattern` | Production matchers under ASan/UBSan; the same cases also run inside the native guest fixture. |
| `make -j4 test-busybox IOMMU_TEST_VENDOR=amd` (or `intel`) | Native production root-disk fixture with two KVM vCPUs. Exercises command dispatch, PATH, quoting, globbing, pipelines, redirection, scripts, statuses, background waits, signal traps, file/directory/link mutations, unprivileged denial, libc helpers and interactive PS/2 backspace/command/exit. The existing root runner then checks persistence and offline filesystem consistency. Artifacts are under BUILD_DIR/busybox-guest/busybox-results. This is functional emulator evidence. |

## Installation and default startup

The embedded namespace generates aliases from `ports/busybox/applets`. All 28
names, including busybox itself, share one immutable inode and ELF backing; mode
is 0555 and the reported link count matches. There is no runtime installation
or duplicated embedded executable for each applet. `/bin/sh` executes ash through
argv[0]. PATH is `/bin:/recovery/bin`, HOME is `/`, TERM is `dumb`, TZ is `UTC0`,
and PS1 is `tunix$ `. The bootstrap account record names `/bin/sh` (or `/bin/bash` in the Bash profile).

Init starts the signed terminal/NIC services, then forks an ordinary shell child
which creates its session and controlling terminal. It inherits only the existing
private NIC connection directory when available. Init remains the orphan reaper
and reports shell exit without automatically respawning it. EOF returns ash's
last command status, so EOF immediately after an interrupted command can produce
a nonzero shell exit status.

Fresh `ROOT_DISK=1` images install the same applets as hard links to one mode-0755
binary in the ext2 staging tree. The installer refuses destination collisions,
including dangling symlinks, and never installs setuid/setgid bits. Existing data
images remain untouched by rebuilds. If an older disk root lacks `/bin/sh`, init's
child reports that fact and tries `/recovery/bin/sh`; PATH finds the embedded
aliases there. Normal upgrade/replacement of existing disk contents remains an
explicit user action. No kernel service image identity is acquired from disk paths.

FAT32 remains a data-filesystem profile, not a boot-root selection. Its mount policy
has no executable file bits; BusyBox executes from the embedded root while
operating on FAT32 data. Ext2 remains the supported writable disk root. Embedded
root commands can inspect/read the OS, but writes to that immutable root fail;
select a writable disk root for persistent files.

Installation and startup tests:

| Test target | Coverage |
| --- | --- |
| `make test-busybox-default` and `test-busybox-default-uefi` | Default installation, alias identity/modes, ordinary-child authority, PATH applets/pipelines, actual PS/2 input, display pixels, foreground stop/resume/interrupt and EOF/reaping. |
| `make test-busybox-root` and `test-busybox-root-uefi` | Fresh production ext2 root, signed services, shell writes through real AHCI and offline e2fsck/persistence. |
| `make test-busybox-fat32` and `test-busybox-fat32-uefi` | Production shell with FAT32 cat/cp/mv/sed/grep/head/tail/touch/rm/mkdir/rmdir, expected chmod refusal, explicit VFS sync and offline data/fsck checks. |
| `make test-busybox-recovery` | Preserves an older disposable root without sh, boots the embedded recovery shell, and verifies source-image preservation. |
| `make test-busybox-install` | Shared manifest, hard links, non-setuid mode and collision refusal. `test-root-image-tools` retains preservation/locking checks. |

The earlier `test-busybox` fixture retains broader scripts, permissions, signals
and job-control coverage. Bash remains an explicit regression profile. Results
and hashes are recorded under `build/busybox-stages56-results.json`.

## Job control

`CONFIG_ASH_JOB_CONTROL=y` is now part of the reviewed profile. The guest fixture
creates an interactive session and explicitly acquires its controlling terminal.
`tools/ahci_test.py` drives foreground cat, background-read SIGTTIN, jobs/bg/fg,
stopped pipelines, Ctrl-C and `mode-job` through PS/2. `tests/terminal_mode_job.c`
checks that a resumed raw-mode job regains its own settings; the echoed shell
commands between stop and fg exercise restoration of the shell's canonical mode.
These tests continue using a disposable ext2 root, not the user's normal images.
See [direct terminal I/O](terminal-direct.md) for enrollment and fallback.
Publish tested BusyBox fork commits before publishing their superproject reference.

## Pager

`less` is installed alongside the native inventory commands and `dmesg` in new
embedded/disposable root images. Existing persistent roots are not automatically
repopulated. `dmesg | less` opens `/dev/tty` independently for keyboard input.
Space/b page, `/` searches, n repeats, and q quits. Marks, bracket matching,
line numbers at startup, -m/-M status and -S truncation are enabled. Redirected
stdout uses BusyBox's ordinary cat behavior. The port adds no Linux procfs
requirement: optional line counting falls back to reopening named files, while
pipes acquire their count as data arrives.

The maintained fork enables its real terminal-size/raw-mode helpers for the
supported native termios subset. Broader raw-input conversion requests fail with
ENOTSUP. `TIOCGWINSZ` obtains the signed terminal service's 80x25 logical viewport;
zero pixel dimensions mean unspecified. Terminal resize, cursor-query fallback,
raw control passthrough, environment options and interactive option changes are
disabled. Untrusted control input is displayed visibly, not executed as terminal
commands. Reverse-video highlighting is implemented by the service screen parser.

The cache retains at most 16,384 wrapped display lines. Reaching that limit emits
an explicit status notice; remaining input is not claimed to have been displayed.
The upstream width policy honors bounded LINES/COLUMNS overrides. The normal
80-column viewport uses small bounded line allocations; a user-selected larger
width increases memory use and allocation failure remains fatal. This is a
bounded in-memory pager, not disk-backed arbitrary-size scrollback.

Native SIGTSTP handling defers terminal I/O out of the signal handler, restores
modes before stopping, then restores pager modes and redraws after foreground
resume. A bounded input poll covers a suspend arriving just before wait entry.
Quit and handled fatal signals restore terminal modes/descriptor flags. SIGKILL
and terminal-srv failure cannot promise application cleanup.

`test-less` and `test-less-uefi` exercise real keyboard input, pipe paging, search,
page movement, suspension/resume, quit, interrupt recovery, safe control display
and a long-line buffer-limit case; UEFI checks actual framebuffer glyphs.
Installed BusyBox tests additionally cover redirected pager output. Terminal tests
check size queries, background queries, invalid copyout and nonterminal rejection.
`test-terminal-screen` covers reverse-video state and colors under ASan/UBSan.
`test-busybox-host` checks both native-subset and networking-enabled Linux builds;
these host binaries do not qualify the Tunix ABI.

Validation on the 9950X passed the full host suite, both Linux fork profiles,
BIOS and UEFI pager tests, including actual UEFI pixels and the buffer-limit case.
The final repeated UEFI launch stalled in OVMF before any Tunix boot output;
the same image passed on retry. Both results are retained in
`build/less-final-uefi{,-retry}.log`, with the retry command/image hash under
`build/less-uefi-evidence`. Other evidence is `build/less-final-{bios,host,host-port}.log`.
This does not qualify the N100 or resolve the existing intermittent OVMF startup
issue documented in [terminal screen handling](terminal-screen.md).

AUTO/MWAITX/masked service execution also passed (`build/less-service.log`). The
BusyBox fork change is committed locally as `12a71f8ff`; it must be published
before publishing a superproject reference for use on another machine.
