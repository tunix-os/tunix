# Native BusyBox port

Stages 1 and 2 are complete for the bootstrap profile: cat, echo, true and false
compile and link against Tunix libc. The result is a static x86-64 ET_EXEC with
CET shadow stacks and no unresolved symbols or host libraries. It is not yet
installed in the embedded/disk root or executed by init. Bash remains default;
ash and the broader command suite are stage 3.

## Source and build

`busybox/` is the maintained Git submodule on `tunix_1_36`, based on upstream
1.36.1. Source changes live in the fork; there is no tarball or patch series.
The superproject pins a commit. Local commits are allowed during development;
publish tested fork commits before publishing a superproject reference to them.
The preparation commits are BusyBox `337f7a9d9` and Tunix `772bbc6`.

Run `make busybox-source` to check the checkout and print its path, or
`make busybox-build` to build the port. The build never changes branches or pulls.
`ports/busybox/config` is the reviewed bootstrap configuration. Host generators
use HOSTCC; target compilation uses `tools/native-cc.py`, native headers/libc,
the existing x86-64-v3 flags and CET. The supported hardware minimum is the
common Intel Tiger Lake / AMD Zen 3 feature baseline, including mandatory kernel
and userspace CET shadow stacks, INVPCID and PKU. `-march=x86-64-v3` is the
compiler instruction target, not the complete hardware admission policy; it does
not lower the supported minimum to Skylake / Zen 1. RDPID is part of the intended
minimum, but is not yet checked by the current CPU admission mask.
The wrapper handles partial links without
startup/libc injection and places startup before archives at executable links.

All generated files stay under BUILD_DIR. Upstream output is in
`ports/busybox-native-build/`; the validated ELF is copied to
`userspace/busybox.elf`. `tunix-build.json` retains the fork revision, local diff,
configuration and ELF hashes. The driver cleans upstream objects before building
because upstream dependencies do not track the native wrapper's implicit inputs.
It fixes locale/timezone and SOURCE_DATE_EPOCH from the source commit. Repeated
clean builds in the same directory produced identical ELF hashes. This does not
claim reproducibility across compiler versions or absolute build paths.

The build checks the exact four-applet table, static/CET ELF properties and
absence of unresolved symbols. A successful link is not guest applet validation.
Upstream licensing and notices remain in the submodule's LICENSE and sources.

## Port boundaries

FEATURE_INET defaults on in the fork. Turning it off guards Internet headers,
address declarations and socket wrappers, excludes resolver/connection objects,
and disables the networking menu. Networking-enabled Linux builds remain tested.
Other applets outside that menu can have network dependencies: this option is
not a promise that arbitrary Linux configurations work without Internet APIs.

TUNIX_BOOTSTRAP selects the four-applet library closure. Linux archive, procfs,
terminal-management, UUID, chroot, vfork and time-setting helpers that are unused
by that closure are excluded, rather than given fake syscall implementations.
The regular library selection remains unchanged when the option is off. Stage 3
must expand/replace this explicit boundary as it qualifies more commands.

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

Path constants do not create nodes. No resolver, Linux syscall shim, setuid
BusyBox, terminal job control or new kernel authority is introduced.

## Validation

- `make test-libc-endian`: native-header pure conversion tests on the host.
- `make test-libc-port`: production helpers under ASan/UBSan, including path/device
  encoding, option errors/resets/end markers and allocated formatting.
- `make test-native-cc`: actual partial links, main in a static archive, CET and
  rejection of an unavailable host library; it never executes a native ELF on Linux.
- `make test-busybox-host`: Linux-host bootstrap and Internet-enabled normal-library
  builds, command dispatch/status, binary stdin copying, missing files and hostname.
  These binaries use host libc and are not evidence of native applet execution.
- `make -j4 test-bash`: KVM native libc/fork/CET and Bash regression, PS/2 editing,
  display and EOF/reaping. The init self-tests also run the shared port-helper
  test against actual Tunix libc and print `userspace: native port libc helpers passed`.

Stages 3–6 remain: expand commands/ash, qualify native shell behavior, install
aliases and select the shell, then run the BusyBox BIOS/UEFI filesystem suite.
Preserve init's service authority and existing writable images. The current
bootstrap ELF has only build/structural validation; native BusyBox execution is
part of that next work, not a claim made by the host command tests.
