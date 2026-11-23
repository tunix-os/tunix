# GNU coreutils {#coreutils_port}

GNU coreutils 9.12 supplies 89 native commands under `/usr/bin`, with manuals
under `/usr/share/man/man1` and upstream license/authorship notices under
`/usr/share/licenses/coreutils`. The default `make demo` root includes this
profile. The shell remains BusyBox ash; `/bin` and embedded `/recovery` retain
the reviewed BusyBox/bootstrap inventory. PATH prefers `/usr/bin`.

## Build and install selection

```sh
make -j32 port-build PORT=coreutils
make -j32 test-coreutils
make -j32 test-coreutils-uefi
make demo
make demo PORTS=                  # Bootstrap commands without GNU packages
make demo PORTS="coreutils bash"  # Explicit selected package closure
```

Select build parallelism for the host. Normal builds/test profiles retain their
independent LTO selection; demo uses production LTO. Explicit qualification uses
`BUILD_DIR=build/wave2-lto USER_LTO=1 KERNEL_LTO=1`.
`make ports-stage PORTS="coreutils"` assembles the payload without starting a VM. Existing disk
installations need an explicit offline refresh; the build never silently updates
a persistent root. See [ports and SDK contracts](ports.md).

The source is a checksum-pinned GNU release archive with ordered patches in
`ports/coreutils/patches`. There is no Linux runtime or host-library linkage.
The port uses the native shared libc, demand-paged image sources, CET and the
SDK's modern x86 baseline. Native libc IFUNC selection remains in use; gnulib
also supplies upstream optimized helpers and portable algorithms where needed.
No kernel SIMD policy changes or permanent worker affinity are introduced.

The patches admit the Tunix triplet, use opaque native stdio through gnulib,
recognize its FILE declaration for mini-GMP, use native pthread affinity for
`nproc`, avoid assuming every resource limit exists, and refuse unavailable
mount enumeration/global synchronization. GNU's regular configure probes discover
ACL and filesystem support; no successful Linux execution is substituted for
native evidence. GMP/OpenSSL/NLS/xattr dependencies are disabled for this profile;
gnulib's bundled integer/hash implementations remain available. POSIX-draft ACL
support is enabled through Tunix's existing libc and ext2 backend.

## Installed command profile

`[`, `b2sum`, `base64`, `base32`, `basenc`, `basename`, `cat`, `chgrp`, `chmod`, `chown`

`cksum`, `comm`, `cp`, `csplit`, `cut`, `date`, `dd`, `dir`, `dircolors`, `dirname`

`du`, `echo`, `env`, `expand`, `expr`, `factor`, `false`, `fmt`, `fold`, `install`

`groups`, `head`, `id`, `join`, `link`, `ln`, `ls`, `md5sum`, `mkdir`, `mktemp`

`mv`, `nl`, `nproc`, `nohup`, `numfmt`, `od`, `paste`, `pathchk`, `pr`, `printenv`

`printf`, `ptx`, `pwd`, `readlink`, `realpath`, `rm`, `rmdir`, `seq`, `sha1sum`, `sha224sum`

`sha256sum`, `sha384sum`, `sha512sum`, `shred`, `shuf`, `sleep`, `sort`, `split`, `stat`, `sum`

`sync`, `tac`, `tail`, `tee`, `test`, `touch`, `tr`, `true`, `truncate`, `tsort`

`tty`, `uname`, `unexpand`, `uniq`, `unlink`, `vdir`, `wc`, `whoami`, `yes`

The recipe is the authoritative install inventory; the native test also checks
startup for the complete profile. `install` comes from upstream's `ginstall`
build target. Bash builtins may shadow external commands; use `/usr/bin/printf`,
`/usr/bin/test`, etc. when testing an external GNU implementation.

## Interfaces and limits

The supporting libc work includes recursive stream ownership, unlocked byte I/O,
opaque buffer observations, `freopen`, C/POSIX wide storage/conversion, floating
classification, `utime`, `gettimeofday`, group enumeration, program-name access,
legacy tokenization, and native directory ownership/batching. See
[portable libc contracts](libc-portability.md). Dynamic and static programs share
these implementations, rather than separate compatibility runtimes.

`uname` reports the running kernel's bootstrap identity: Tunix, nodename `tunix`,
release `development`, version `unversioned`, architecture `x86_64`. This is not a
Linux version promise. Hostname mutation/UTS namespaces are not implemented.
`nproc` uses the caller's admitted thread mask; `--all` uses the kernel-published
online count, including with clock fallback. Its OpenMP environment overrides
retain upstream semantics. No service or driver is pinned to a CPU.

`stat` file mode is available, and `stat -f` uses a generic VFS allocation snapshot
implemented by ext2. Unknown backends return ENOTSUP. Counts use filesystem block
units, include metadata allocation and subtract ext2-reserved blocks from
`f_bavail`; observations do not force synchronization. Mount-table enumeration
is not implemented, so `df` is excluded and mount-list-dependent options can
report unavailability. This is not a synthetic `/proc/mounts` implementation.

`sync FILE...` and `sync -d FILE...` use real `fsync`/`fdatasync`. Global sync and
`sync -f` are unavailable and return a failure, including no-argument invocation.
The upstream successful no-op for hosts lacking `sync` is deliberately rejected.
Clock mutation and unsupported administrative options also return errors.

Libc offers ASCII in C/POSIX and Unicode scalar handling in C.UTF-8. Filename and
content bytes are preserved. The port uses C conventions and ships without
translated message catalogs. Account lookup/enumeration retains descriptive bootstrap root
metadata, with numeric IDs for other credentials; it is not an authentication
or mutable `/etc/passwd` implementation. ACL permissions remain kernel-enforced.
Extended attributes and SELinux/Smack contexts are outside this profile.

Tools requiring missing platform/administrative facilities remain excluded:
`arch`, `coreutils` (single-binary form), `hostname`, `kill`, `uptime`, `chcon`,
`chroot`, `df`, `hostid`, `logname`, `mknod`, `nice`, `pinky`, `runcon`,
`stdbuf`, `stty`, `timeout`, `users`, and `who`. This does not remove similarly
named bootstrap commands already supplied by BusyBox/native recovery.

## Validation

`test-coreutils[-uefi]` installs the actual package and a native C fixture on a
fresh ext2 root, boots Tunix and executes through the real shell. It checks all
89 program startups and exercises file/directory operations, failed operations,
hard links/symlinks, modes/ownership, ACL copying, timestamps, sparse/large
copies, text/number/date parsing, hashes and binary data. The directory test
crosses several 14-entry buffer batches and checks rewind, FD ownership and
unchanged cwd. Filesystem queries check capability-mode FD rights separately
from pathname authority. Source fixtures live under `tests/ports/coreutils-smoke`.

The host conversion tests use the production wide implementation under
ASan/UBSan; recursive stream/fork and platform metadata tests execute in the
native userspace suite. Broad qualification results are recorded in
[ports validation](ports-validation.md); functional emulator tests are not
physical-platform or performance claims.
