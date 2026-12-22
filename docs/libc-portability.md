# Portable libc interfaces {#libc_portability}

These interfaces support native source ports through the [C SDK](ports.md).
They share Tunix's existing libc, TLS, wait helpers and kernel authority checks.
They do not provide Linux binary compatibility or full POSIX/C conformance.
[GNU coreutils](coreutils-port.md) is the first broad consumer of this extension.

## Streams and directories

`FILE` remains opaque. `flockfile`, `ftrylockfile` and `funlockfile` provide recursive
ownership, including ordinary locked I/O inside an explicit acquisition. Nesting
is per logical thread, independent of CPU migration; contention uses native wait
helpers. Unlock on the acquiring thread and order multiple stream acquisitions
consistently. Do not retire a stream while another caller retains its pointer.
As with the existing fork protocol, fork may wait for other threads' stream I/O.

Fork preparation acquires stream ownership. The child drops only preparation's
nesting and removes vanished waiter state, preserving the caller's explicit
nesting and buffered contents. It retains independent COW buffers. Raw kernel
fork calls do not run these libc hooks. Explicit input ownership suppresses
implicit cross-stream prompt flushing to avoid registry/stream lock inversion;
flush prompts before acquiring input ownership.

Ordinary terminal reads retain
automatic line-buffered prompt flushing.
Global flush and prompt walks pin one stream at a time. They release the
registry before acquiring its stream lock or writing. New opens go ahead of
the walk and cannot extend it. Close withdraws the association immediately.
The last walker releases the allocation. Fork retries its registry freeze
after waiting outside the registry for a busy stream.

Unlocked byte/status functions require caller exclusion when the stream is
shared. `stdio_ext.h` publishes pending output, unread input (including ungetc),
access/direction, buffer size and line-buffer observations without revealing
layout. Callers use `flockfile` around concurrent observations. `__fpurge` discards
buffered data without repositioning the FD; `__fseterr` sets the error indicator.
Neither operation authorizes descriptor access or flushes data to disk.

`freopen(path, mode, stream)` retains FILE identity, closes the previous FD,
discards old buffered state and opens the new association. Failure closes the old
association too. Null-path mode changes are unsupported and fail with EINVAL.
The existing byte streams do not implement general wide-stream orientation.

`popen` starts `/bin/sh -c` with the caller's environment. Modes `r`/`w` select
one direction; the `e` extension retains CLOEXEC on the parent stream. Other modes
fail with EINVAL. Pending streams register before clearing CLOEXEC; a popen child
closes previous/pending popen parent ends through the existing fork-repair gates.
Ordinary fork inherits streams normally. No registry/stream lock spans exec or
pclose's child wait. `pclose` consumes the stream, waits through EINTR and returns
the raw wait status; a fork child cannot reap a sibling's inherited command and
receives ECHILD. Use pclose for popen streams; fclose alone does not reap them.

`fdopendir` transfers FD ownership only on success. It validates directory type
with STAT authority and enumerates with READDIR authority, preserves descriptor
flags and keeps the original mounted view. It neither resolves `/proc/self/fd`
nor changes cwd. `closedir` closes that exact description; failed admission leaves
it with the caller. Individual DIR streams require caller serialization.

Each stream holds at most fourteen native directory entries in one mapped page.
Refills use one getdents operation per batch; `rewinddir` resets both the backend
cursor and buffered entries after a successful seek. Returned pointers are borrowed
until the next stream operation. Do not manipulate a transferred FD's position
independently of the stream.

## C/POSIX conversion and classification

`wchar.h` supplies ASCII conversion in C and restartable UTF-8 conversion in
C.UTF-8. Invalid bytes or wide scalars fail with EILSEQ. A zero input
extent returns `(size_t)-2` without consuming data. Measuring with a NULL output
leaves the source cursor unchanged; successful terminator conversion sets that
cursor to NULL. Array limits count output elements. A zero-initialized mbstate_t
represents the initial state.

Wide copies/moves reuse the native runtime-selected memory primitives. Narrow
filename/content APIs continue to preserve raw bytes. The existing libc pattern
matcher retains its separate private byte-decoding policy; adding public strict
C-locale conversion does not change its UTF-8-byte preservation contract.

`wctype.h` supplies the twelve wide classifications, simple scalar case
mapping and named wctype/wctrans descriptors. The C locale uses ASCII.
C.UTF-8 uses Unicode 17.0 data and assigns width per scalar, with zero-width
combining and format characters and two columns for wide/fullwidth characters.
Digits and hexadecimal digits use the ASCII sets. The generated tables and
their regeneration script are derived from the [Unicode Character Database](https://www.unicode.org/Public/17.0.0/ucd/).

Regenerate the checked-in table with
`python3 tools/generate_unicode_ctype.py UCD.zip userspace/libc/unicode_ctype_data.inc`.
The generator checks the archive's SHA-256 and the data license is in
`third_party/unicode/LICENSE`.
Legacy isascii/toascii are also available. GNU mempcpy returns the copy's end
pointer and reuses the runtime-selected memcpy primitive. Its native object
boundary prevents hosted LTO from lowering its own implementation recursively.

`math.h` supplies floating constants, compiler classification/comparison macros
and selected double-precision elementary functions, including powers, trig,
logarithms, rounding and decomposition. The [Vim port](vim-port.md) documents
source provenance and math limits. Type-generic macro operands evaluate once.
The SDK still refuses a separate unported `-lm`; these functions are in native
libc. Full float/long-double families and errno-based math error reporting remain
future work. There is no host libm fallback.

## Time, identity and configuration

`gettimeofday` uses the existing realtime clock path and truncates nanoseconds
to microseconds. The obsolete timezone argument must be NULL; otherwise it fails
with EINVAL. Clock admission/fallback and checked fast reads remain unchanged.
`alarm` and ITIMER_REAL use the [process timer contract](process-limits.md#process-interval-timers).
`utime` forwards seconds through utimensat, preserving native namespace, rights
and timestamp-resolution rules. No wall-clock mutation API is added.

`uname` reports `Tunix`, the node name, the kernel build version in both
release fields and `x86_64`. The default node name is `tunix`. An
[isolated worker](confinement.md) can inherit a private label from its
launcher. Both `uname` and `gethostname` report that label to every
member. No caller can use a label as proof of service identity.

`_SC_NPROCESSORS_CONF` and `_SC_NPROCESSORS_ONLN` read the kernel-owned readonly
auxiliary page's admitted online count with sequence validation. CPU topology is
valid independently of clocksource qualification; no RDTSCP or clock syscall is
needed for this query. With no hotplug/offline configuration, the two counts are
equal. This count grants no placement authority. Current thread affinity remains
a separate process-ceiling-constrained query; GNU nproc uses that mask by default.

`getprogname` returns a borrowed basename of startup argv[0]. `setprogname` retains
a borrowed name; callers synchronize mutation and preserve its storage. Group
enumeration and keyed account lookup read namespace-local passwd/group files.
Enumeration shares an atomic byte cursor and returns per-thread storage; `_r`
variants pack records into caller storage. Supplementary-group discovery uses
exact member names and deduplicated GIDs; credential changes remain kernel checks.
These public files describe identities, not authentication authority.

Legacy `strtok` uses per-thread cursor state; `strtok_r` is preferred for nested
parsers. `getdtablesize` returns the native descriptor ceiling. Integer absolute
value helpers retain C's nonrepresentable-minimum rule. Numeric fcntl/clock macros
support preprocessor probes as well as native expressions; SDK tests check ABI
values. EOPNOTSUPP aliases ENOTSUP, and EDOM describes numeric-domain failures.

`_SC_PHYS_PAGES` and `_SC_AVPHYS_PAGES` query readonly `vm.physical_pages` and
`vm.free_pages` through native sysctl. Physical counts describe managed RAM, excluding MMIO holes. The free count
reports immediately free allocator frames and excludes allocator-local caches.
These are snapshots, not allocations or a Linux-style reclaimable-memory forecast.

## Program execution and file locking

`execl`, `execlp` and `execle` collect sentinel-terminated arguments into a bounded
64-entry stack vector, then reuse execv/execvp/execve. execle reads the environment
vector after the NULL sentinel. Existing combined argv/envp count/byte limits
still apply; no new PATH search or credential-transition policy is introduced.

`execvpe` shares `execvp`'s search through the caller's `PATH`. It supplies
the explicit environment to the new image, including to `/bin/sh` when the
existing executable-text fallback runs. Names with a slash bypass PATH lookup.
The default search path is `/bin`. [GNU `execvpe` reference](https://raw.githubusercontent.com/bminor/glibc/master/posix/execvpe.c)

### Advisory file locks

| Interface | Owner and range | Contention and release |
| --- | --- | --- |
| `lockf` | Uses process-owned `fcntl` byte-range locks. Length is relative to the current offset. Negative lengths extend backward and zero extends through EOF and future growth. | `F_LOCK` waits interruptibly and is cancellable. `F_TEST` reports a competing lock as `EACCES`. |
| `flock` | Shared or exclusive whole-file lock on a regular file or directory. The open description retains ownership across dup, fork, exec and descriptor transfer. | A contended conversion drops the current lock, then waits or returns `EWOULDBLOCK`. Explicit unlock or release of the final descriptor/transfer drops the lock. |

Both `flock` acquisition and unlock require the descriptor's `LOCK` right.
Waits are interruptible. Participants reuse demand-funded inode-local state
until final close and waiter retirement. Ext2 and FAT32 guest tests cover
`lockf` conflicts, ownership and offset preservation.
[POSIX lockf](https://man7.org/linux/man-pages/man3/lockf.3p.html) ·
[Linux flock](https://www.man7.org/linux/man-pages/man2/flock.2.html)

## Filesystem observations

`statvfs` resolves through the caller's process filesystem view. `fstatvfs` pins
the original description with STAT rights and remains usable in capability mode;
pathname queries do not recover ambient authority there. The native fixed layout
is `tunix_fs_info`; additive extensions must not change it. Filesystem identity
is boot-local and observational, never a mount-management handle.

A backend callback provides allocation counts under its own lifecycle/accounting
admission, with no descriptor/namespace locks held. VFS adds the selected
attachment's readonly/nosuid/nodev/noexec policies. Borrowed or detached directory
FDs continue to describe their original view. Unsupported backends return ENOTSUP
rather than fabricating capacity or available-space values.

| Backend | Space accounting |
| --- | --- |
| ext4 | Use live superblock counters including the pending journal view. Read wide counts on `64bit` volumes. |
| ext2 | Count live allocation reservations. Refresh invalidated counters from buffered superblock bytes. |
| FAT32 | Report allocatable and free clusters. The absence of an inode pool is reported as `UINT64_MAX`. |

The ext filesystems include metadata in the totals and exclude reserved
blocks from the available count even for root. The query neither reserves
space nor forces a writeback. See [mounts and df](mount-filesystems.md)
for namespace behavior.

## Validation

`make test-libc-wide` exercises the production conversion/storage implementation
under ASan/UBSan. `test-userspace` checks native wide conversion, identity, clock
counts, wall-time conversion, recursive stream exclusion and fork repair.
`test-sdk-tools` audits relocated headers, flag values, native record sizes,
compiler/linker isolation and shared/static ELF boundaries. `test-coreutils` and
`test-coreutils-uefi` exercise the packaged tools on disk, including native
filesystem queries, confinement, FD rights, multi-batch enumeration and ACL copies.
Use the qualified service hardware/AUTO/masked profiles and explicit LTO builds
after changing libc wait, TLS, runtime or mapping contracts.


### Sparse allocation and buffered line input

Native `calloc` consults mallocng’s zero-fill metadata. Fresh anonymous pages
stay demand-paged until the caller touches them. Reused storage without that
guarantee is cleared before return. `fgets` and `getdelim` search the current
stream buffer for the delimiter and copy spans under one stream lock. Account
file lookups use the same reader with a 64 KiB record limit, including when
the final record ends at EOF.
