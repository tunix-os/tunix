# Userspace filesystems and libfuse {#userfs}

A program can publish a filesystem below a directory it owns. Applications
open ordinary paths. The kernel resolves names, checks permissions and owns
file descriptions, mappings and cached pages. A process supplies the
filesystem-specific operations through [libfuse 3.18.2](https://github.com/libfuse/libfuse/tree/fuse-3.18.2).

Use [GIO](gvfs.md) directly when an application understands URIs. Use a
userspace mount for programs that need filenames or file descriptors. Local
ext4, ext2, FAT32 and block I/O stay on their existing kernel paths.

## Mount a filesystem

Use a fresh private directory. The examples run the provider in the foreground.
Use a second terminal to browse the directory and unmount it.

| Task | Command |
| --- | --- |
| Prepare a directory | `mkdir -m 700 "$HOME/view"` |
| Browse an archive read-only | `fuse-archive -f -o ro sample.tar "$HOME/view"` |
| Or connect to an SSH account | `sshfs -f user@host:/path "$HOME/view"` |
| Inspect the contents | `ls -la "$HOME/view"` |
| Finish normally | Close the files, leave the directory and run `fusermount3 -u "$HOME/view"` |
| Recover a stuck connection | `fusermount3 -uf "$HOME/view"` aborts outstanding work in every view of that connection. Unconfirmed writes may be lost. |

The desktop already runs a projection under `$XDG_RUNTIME_DIR/gvfs` when
GVfs starts. Let the session manage its lifetime. For SFTP, configure
OpenSSH host verification and credentials as usual.

## Provider API

Build ordinary high-level `fuse_operations` or low-level `fuse_lowlevel_ops`
programs against `libfuse3-dev`. The provider runs under its own account.
It needs neither a setuid helper nor a device or block-storage grant.

For example, copy `tests/userfs/reference.c` into Tunix and build it with
the installed compiler. Tunix libc provides pthreads and dynamic loading.
Use the flags from `pkg-config` directly.

```sh
gcc -O2 -o reference reference.c $(pkg-config --cflags --libs fuse3)
mkdir -m 700 view
./reference -f -o ro "$PWD/view"
```

Read `view/bytes` from a second terminal and run `fusermount3 -u view` when
finished. The low-level example in `tests/userfs/async.c` uses an external
event loop and replies to two reads in reverse order.

| Choice | Effect |
| --- | --- |
| `-o ro` | Kernel rejects mutations and writable opens. |
| `-o auto_unmount` | Retire the mount on provider exit. Otherwise a disconnected mount stays visible for inspection or explicit removal. |
| `-o allow_other` | Only a root mount may admit other accounts. Mode checks remain in force. |
| `-o max_read=N,max_pages=P` | Limit read bytes and size the exchange in pages. The provider can negotiate smaller transfers during INIT. |
| `-o writeback_cache` | Offer delayed writes. The provider must also request `FUSE_CAP_WRITEBACK_CACHE` at initialization. |
| `fi->direct_io` | Bypass cached data on this open. File mapping is unavailable. |
| `fi->keep_cache` | Keep clean pages across cached opens. Without this, opening can invalidate old data. |

A low-level event loop can poll `fuse_session_fd()` and use
`fuse_session_receive_buf()` and `fuse_session_process_buf()`. Keep an
asynchronous request handle until its one reply. Copy any input needed
after the callback. The next receive may reuse that buffer.

The descriptor speaks the native transport in `<tunix/userfs.h>`. Linux
programs that open `/dev/fuse`, issue device ioctls or read and write raw
frames on that fd need an adapter. The port preserves libfuse callbacks and
uses FUSE 7.38 message layouts internally. The [upstream wire header](https://github.com/libfuse/libfuse/blob/fuse-3.18.2/include/fuse_kernel.h)
is pinned with the port. The kernel advertises only implemented features.

## Authority and lifetime

| Boundary | Rule |
| --- | --- |
| Attach | Pin a covered directory beneath the process root in its mount namespace. An ordinary account must own it and have write and search access. Group or other write permission prevents attachment. Shared propagation is refused. |
| Use | By default real, effective and saved user and group IDs must match the owner. The kernel enforces `nodev`, `nosuid` and `noexec`. Only regular files, directories and symbolic links can originate in replies. |
| Serve | The first worker mapping binds the connection to a process incarnation and executable image. A daemon may fork before binding. Each worker uses a private, charged mapping, and the kernel retains its frame identity and size. |
| Fork and exec | Children receive inert addresses with private discard frames. A copied fd cannot publish replies for a bound parent. Successful exec or last-thread exit retires the provider even when another process holds a copy of its fd. |
| Interruption | A request withdrawn before dispatch returns `EINTR`. An issued mutation can have an unknown outcome. Tunix reports `EIO`, sends a best-effort INTERRUPT and never retries the edit. Check actual state before trying again. |
| Disconnect | Waiters wake and new I/O on old handles fails with `ENOTCONN`. Late completions cannot target a replacement. Ordinary unmount of a busy view returns `EBUSY`. |

An abort cannot recall bytes a client already read or mapped. A resident
mapping can still contain old data. No old mapping can fill pages from a
replacement provider. Unmap and reopen after reconnecting.

An endpoint is a dependency. Keep its executable, working files and
credentials outside the served tree. A synchronous request back into the
serving process fails with `EDEADLK`. Cycles between separate providers
remain the administrator's responsibility.

## Who does the work

| Operation | Kernel | Provider |
| --- | --- | --- |
| Lookup and stat | Reuse positive and negative entries and attributes until expiry. Recheck topology and permissions after a miss. | Supply identity, generation and separate entry and attribute lifetimes. Zero lifetime permits use in the current walk. |
| Sticky directories | Refresh the file's owner before unlink or rename if ownership affects the decision and the attributes have expired. | Return current ownership from GETATTR even when the name is still cached. |
| Enumeration | Keep an open-handle window and opaque continuation offsets. Request attributes on the first window and after name lookups when adaptive READDIRPLUS is negotiated. | Emit complete records with positive advancing cookies. Only PLUS records convey lookup references. |
| Edit | Reserve affected directories, drop namespace locks, then publish or expire the names once. Preserve open handles across rename and unlink. | Implement create, mkdir, link, symlink, remove, rename and attribute updates. |
| Extended attributes | Check access and expose the `user.*` namespace. | Get, set, list and remove values. |
| Notification | Deliver VFS changes to [file monitors](fsnotify.md). Invalidate names, attributes and pages on provider notifications. | Send INVAL_ENTRY, DELETE or INVAL_INODE for external changes. A dirty inode can reject invalidation with `EBUSY`. |
| Retirement | Aggregate lookup counts per inode, release open handles and drop cache ownership on retirement. | Process FORGET without replying. FLUSH can report close errors. RELEASE runs after the last handle reference. |

The kernel queues descriptors for waiting callers. Workers pull requests
from the same connection and may answer out of order. No kernel address or
application page is exposed. Kernel copies use checked lengths and a private
header snapshot. Libfuse's internal loops can consume mapped requests directly
and ordinary read callbacks can fill a mapped reply. Each cold operation still
crosses the kernel boundary.

| Worker operation | Purpose |
| --- | --- |
| `TU_UF_MAP` | Borrow a wired exchange buffer. Each slot holds one payload and space for the protocol header. |
| `TU_UF_RECEIVE`, `TU_UF_REPLY` | Identify work by its connection-local request ID. RELEASE and FORGET retire resources even when no client waits for a response. |
| `TU_UF_QUERY` | Inspect the queue, peak concurrency, live slots and operation counts. |
| `TU_UF_UNMAP` | Return an idle slot and its wired credits as a worker retires. Discard the address after success. |
| `TU_UF_STOP`, `TU_UF_DETACH` | Stop request processing, then withdraw the mount. Closing the last endpoint also retires its slots. |

If the kernel cannot queue an essential retirement, it stops the channel.
The next receive reports `ENODEV`. The provider should release its session
and any remaining handles. A queued INTERRUPT is best effort.

Synchronous calls carry the caller's effective IDs. Kernel-initiated work
such as writeback, FORGET, RELEASE and INTERRUPT carries the mount owner's
IDs and PID zero. Check access at open and use the returned handle for
delayed writes. The thread that happened to reclaim a page has no authority
over that file.

## Cache and writeback

The modes follow the [Linux FUSE I/O model](https://docs.kernel.org/filesystems/fuse/fuse-io.html).
Tunix negotiates its supported subset during INIT.

| Mode | Data path | Mappings |
| --- | --- | --- |
| Cached, write-through | A miss fills the [shared VM cache](vm-cache.md). A successful write reaches the provider before return and invalidates affected pages. | Shared read and private copy-on-write |
| Direct | Read and write through the provider on each call, including short results. | None |
| Cached, writeback | Buffer edits in the canonical cache, protect writable aliases, send contiguous snapshots and clean only unchanged versions. | Also shared writable and `msync(MS_SYNC)` |

Enable writeback only when the provider can honor a single cache authority.
For a partial page, the provider may receive READ on a file originally opened
write-only. The kernel resolves append offsets. A dirty inode retains a writable
handle through completion. A direct and a cached handle cannot coexist on the
same inode in writeback mode. SSHFS and GVfs use conservative defaults.

The cache worker submits snapshots asynchronously. A delayed response
does not hold up unrelated backings. Dirty pages share the mount's device
budget. The existing cache and dirty [tuning controls](vm-cache.md) apply.
There is no separate filesystem cache size or fixed worker count in the kernel.

Sequential reads and faults grow their next request up to the negotiated
transfer size. Only a cache miss consults the stream history. Set
`vm.readahead_pages=0` to remove speculative bytes. A read fault can also
install nearby resident pages. Set `vm.fault_around_pages=1` to install just
the faulting page. These [controls](runtime-tuning.md) also affect local files.

Use `fsync` or `fdatasync` to drain a file and request the provider's fence.
Explicit close drains buffered edits and calls FLUSH when applicable.
Replacing a descriptor with `dup2` also waits for FLUSH but cannot report
the displaced file's error. A provider can receive FLUSH more than once
per handle. Reserve RELEASE for final cleanup.

`syncfs` drains the volume and requests SYNCFS. Each open description
observes delayed volume errors independently. A short writeback or a lost
completion fails the file. The system cannot promise a remote media flush
that a backend does not implement.

File locks are local to Tunix. The transport does not negotiate remote
locking, passthrough file descriptors, device operations or executable
backing. It does not grant a userspace server authority over a disk mount.

## Validation

Run guest targets individually with `make -j32` on the development host.

| Target | What it checks |
| --- | --- |
| `test-userfs-linux` | Portable reference and asynchronous event loop against Linux libfuse3. Requires a usable host FUSE installation. |
| `test-userfs`, `test-userfs-uefi` | Foreground and daemonized providers, small exchanges, archive reads, writes, permissions, malformed replies, cancellation, replacement, mappings, delayed errors and shutdown with a blocked request |
| `test-userfs-pressure` | Same tests with 4,096 cache pages and 128 dirty pages per backing. Confirms eviction and refault behavior. |
| `test-userfs-ssh`, `test-userfs-ssh-uefi` | Real OpenSSH login, 4 MiB SSHFS transfer, GIO SFTP and access to the same files through the login projection |
| `test-gvfs`, `test-gvfs-uefi`, `test-gvfs-desktop` | [Desktop integration and recovery](gvfs.md), including a non-root graphical login |
| `benchmark-userfs` | Cached and direct reads with 1, 2, 4, 8, 16 and 24 readers, sequential faults and verified loopback writes. Set `SERVICE_BENCH_VCPU_CPUS` and `SERVICE_BENCH_HELPER_CPUS` to match the host. |

### Performance reference

Medians of three separate runs on a Ryzen 9950X. Tunix ran in an 8 GiB
KVM guest with production LTO and 24 pinned vCPUs across two LLCs. Native
Linux used the same 24 hardware threads. Both used libfuse 3.18.2 and the
same test sources. The read provider synthesizes bytes. Loopback writes
include `fsync` and check the backing file independently afterward. Tunix
used guest ext4 on AHCI and Linux used host XFS, so the write times include
different storage paths.

| Operation | Tunix | Native Linux |
| --- | ---: | ---: |
| First 64 MiB read, 1 MiB requests | 13.31 ms | 7.69 ms |
| Same read from cache | 3.95 ms | 2.92 ms |
| Direct 64 MiB read, 1 MiB requests | 4.03 ms | 3.84 ms |
| Cold 64 MiB read, 4 KiB requests | 26.50 ms | 7.48 ms |
| Cold 64 MiB mapped scan | 12.01 ms | 7.11 ms |
| Cached stat, mean per call | 1.35 µs | 0.11 µs |
| Enumerate 10,004 entries | 3.29 ms | 0.67 ms |
| Cached 4 KiB random read, 24 readers, p99 | 5.55 µs | 2.79 µs |
| Direct 4 KiB random read, 24 readers, p99 | 184.51 µs | 37.35 µs |
| Write 16 MiB in 4 KiB chunks, through / writeback | 54.81 / 19.34 ms | 25.92 / 19.36 ms |
| Write 16 MiB in 1 MiB chunks, through / writeback | 10.78 / 12.21 ms | 6.73 / 7.25 ms |

The page-by-page scans use 64 MiB plus 37 bytes to exercise the last page.
Merging sequential misses reduced provider READs from 16,385 to 259.
Installing nearby resident pages on read faults further reduced trips
through the VM. Large writes already amortize dispatch, so enabling
writeback solely for those transfers can cost more than it saves.

Tail latency varies across runs. With 24 readers the guest's cached p99
ranged from 4.88 to 21.88 µs. A separate confirmation run measured 20.59 µs.
Direct p99 stayed between 182 and 189 µs. For small random reads, bypassing
the cache adds a provider round trip to each call.

The following placement matches the measured machine. Check the actual
core, SMT and LLC layout with `lscpu -e` before choosing CPU lists.
Only the host placement is fixed. The guest schedules its workers freely.

```sh
make -j32 benchmark-userfs IOMMU_TEST_VENDOR=amd \
  SERVICE_BENCH_VCPU_CPUS=1,17,2,18,3,19,4,20,5,21,6,22,9,25,10,26,11,27,12,28,13,29,14,30 \
  SERVICE_BENCH_HELPER_CPUS=0,8,16,24
taskset -c 1-6,9-14,17-22,25-30 make -j32 test-userfs-linux USERFS_WORKERS=sweep
```

To repeat the Linux measurements, run `test-userfs-linux` once for each
`USERFS_WORKERS` value `sweep`, `pages`, `faults`, `through` and
`writeback`. Repeat `sweep` with `UF_DIRECT=1`. The random test runs
1,000 reads per thread. Its `read4k_ns_per_op` is elapsed time divided by
completed operations. Use `p50_ns` and `p99_ns` for individual call latency.
