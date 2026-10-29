# Native BusyBox port (in progress)

The intended port uses Tunix libc, native syscalls and CET, with ash eventually
installed as `/bin/sh`. Tunix init retains PID1 and service authority. Bash
remains the default during the port. No BusyBox executable is installed yet.

## Build foundation

`busybox/` is the maintained Git submodule, currently on `tunix_1_36` based
on upstream 1.36.1. The superproject pins its commit. Make source changes in the
fork; there is no tarball manifest or local patch series. Publish tested fork
commits before updating the superproject reference.

`make busybox-source` checks the checkout and prints its path. `make busybox-build`
builds native libc and configures cat/echo/true/false with Internet helpers off.
Host generators use HOSTCC; target code uses the native compiler wrapper and
Tunix headers/libraries. Out-of-tree output lives in
BUILD_DIR/ports/busybox-native-build. The driver serializes builds and cleans
objects before rebuilding to account for implicit native-header changes. It
never switches branches, pulls commits, or installs an incomplete executable.

## Dependency audit and current checkpoint

The first compile failed on byteswap.h. Native byte-swap and endian conversion
headers now supply single-evaluation, correctly sized conversions for x86_64.
`make test-libc-endian` compiles with the target headers and runs the pure helper
test on the host; this is not guest execution evidence.

The fork now guards resolver/INET declarations with FEATURE_INET (default on),
conditions four network-only libbb objects on it, and gates networking applets.
The native bootstrap profile disables it. The first submodule compile passes
netdb.h and stops at paths.h. This is not yet proof that all shared-library
network dependencies have been removed. Other unconditional headers needing
audit include libgen.h, sys/sysmacros.h and sys/param.h.

Steps 1 and 2 are not complete: no BusyBox executable has linked. Continue the
shared-library dependency audit, add genuine libc interfaces and focused tests,
and validate the default-enabled Internet profile on the host. Grow the native
configuration to ash/ls after bootstrap applets link. Preserve fork, CET
nonlocal-jump and Bash coverage when shared runtime behavior changes.

Later stages add command coverage, embedded/disk aliases, an explicit shell
selection and BIOS/UEFI keyboard/filesystem tests. Existing root images must not
be silently recreated. Job control and BusyBox privileged/system administration
applets remain outside the initial profile.
