# GNU coreutils {#coreutils_port}

GNU coreutils 9.12 supplies 89 native commands under `/usr/bin`, with manuals
under `/usr/share/man/man1` and upstream license/authorship notices under
`/usr/share/licenses/coreutils`. The default `make demo` root includes this
profile. The default demo login shell is [zsh](terminal-userland.md). Scripts can still use BusyBox `/bin/sh`, and recovery keeps its embedded commands.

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
`nproc`, check which resource limits exist, and report unavailable operations in
the GNU port. GNU's regular configure probes discover
ACL and filesystem support; no successful Linux execution is substituted for
native evidence. GMP/OpenSSL/NLS/xattr dependencies are disabled for this profile;
gnulib's bundled integer/hash implementations remain available. POSIX-draft ACL
support is enabled through Tunix's existing libc and ext2 backend.

## Installed command profile

| Task | Installed commands |
| --- | --- |
| List and inspect files | `dir`, `dircolors`, `du`, `ls`, `od`, `stat`, `vdir` |
| Resolve names and paths | `basename`, `dirname`, `pathchk`, `pwd`, `readlink`, `realpath` |
| Create, link and modify files | `cp`, `dd`, `install`, `link`, `ln`, `mkdir`, `mktemp`, `mv`, `rm`, `rmdir`, `shred`, `sync`, `touch`, `truncate`, `unlink` |
| Inspect or change identity and permissions | `chgrp`, `chmod`, `chown`, `groups`, `id`, `whoami` |
| Digest or encode bytes | `b2sum`, `base32`, `base64`, `basenc`, `cksum`, `md5sum`, `sha1sum`, `sha224sum`, `sha256sum`, `sha384sum`, `sha512sum`, `sum` |
| Select, combine and order records | `cat`, `comm`, `csplit`, `cut`, `head`, `join`, `paste`, `shuf`, `sort`, `split`, `tac`, `tail`, `tee`, `tsort`, `uniq` |
| Format and count text | `expand`, `fmt`, `fold`, `nl`, `pr`, `ptx`, `tr`, `unexpand`, `wc` |
| Evaluate expressions and format values | `[`, `echo`, `expr`, `factor`, `false`, `numfmt`, `printf`, `seq`, `test`, `true`, `yes` |
| Inspect and run programs | `date`, `env`, `nohup`, `nproc`, `printenv`, `sleep`, `tty`, `uname` |

The recipe is the authoritative install inventory; the native test also checks
startup for the complete profile. `install` comes from upstream's `ginstall`
build target. Bash builtins may shadow external commands; use `/usr/bin/printf`,
`/usr/bin/test`, etc. when testing an external GNU implementation.

## Interfaces and limits

For the underlying stream, numeric, directory and locale interfaces, see [portable libc](libc-portability.md). The port preserves filename and content bytes, uses C conventions, and ships without translated catalogs.

| Command or feature | Tunix behavior |
| --- | --- |
| `uname` | Reports `Tunix`, node `tunix` and machine `x86_64`. Release and version both come from the running kernel's build version. |
| `nproc` | Reports the caller's admitted thread mask with upstream OpenMP overrides. `--all` uses the published online CPU count, including with clock fallback. |
| `stat -f` | Reads VFS allocation counters without a sync. Ext2 counts metadata and excludes reserved blocks from `f_bavail`. Unknown backends return `ENOTSUP`. The separate [native df](mount-filesystems.md) queries the mount namespace. |
| GNU `sync` | `sync FILE...` uses `fsync` and `sync -d FILE...` uses `fdatasync`. The port rejects unavailable global or filesystem-wide operations. |
| User/group names | Libc looks up the namespace's public account files. The kernel enforces numeric permissions and ACLs. See [account authority](multi-user.md). |
| Security metadata | The port supports POSIX-draft ACLs on ext2. Generic xattrs and SELinux/Smack contexts are outside the package profile. |

The GNU package excludes `arch`, the single-binary `coreutils`, `hostname`, `kill`, `uptime`, `chcon`, `chroot`, `df`, `hostid`, `logname`, `mknod`, `nice`, `pinky`, `runcon`, `stdbuf`, `stty`, `timeout`, `users` and `who`. Some names have separate native or BusyBox implementations.

## Validation

`test-coreutils[-uefi]` installs the actual package and a native C fixture on a
fresh disk root, boots Tunix and executes through the real shell. It checks all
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
