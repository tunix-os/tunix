# File and directory notifications {#filesystem_notifications}

Use `<sys/inotify.h>` to watch a file or the immediate children of a
directory. The VFS delivers events to a file descriptor. No helper process,
periodic scan or compatibility mount is needed.

For an editor that saves by replacing a file, **watch the parent directory**.
A watch on the old inode stays with that inode. To follow a directory tree,
install one watch per directory and reconcile new subtrees as they appear.

## Read a stream

| Step | Contract |
| --- | --- |
| Create | Pass both `IN_NONBLOCK` and `IN_CLOEXEC` to `inotify_init1` for an event loop. `inotify_init()` creates a blocking, inheritable descriptor. |
| Subscribe | `inotify_add_watch(fd, path, mask)` returns a positive watch descriptor (`wd`), local to this instance. Zero masks, unknown bits and conflicting update flags return `EINVAL`. |
| Wait | `poll`, `select` and `epoll` report readability. With edge triggering drain until `EAGAIN`. Retry an interrupted wait or read if appropriate. |
| Decode | Each record contains `wd`, `mask`, `cookie` and `len`. Advance by `sizeof(struct inotify_event) + len`. A nonzero `len` includes the NUL-terminated component and zero padding. |
| Size | `ioctl(fd, FIONREAD, &bytes)` samples the unread byte count as an `int`. A concurrent reader can consume the data. A short buffer that cannot fit the next complete record gives `EINVAL`. |
| Retire | `inotify_rm_watch(fd, wd)` ends the subscription. Handle `IN_IGNORED` before discarding bookkeeping for earlier unread events. Closing the last instance reference releases its watches. |

An instance belongs to the open description. `dup`, fork, inheritance across
exec and `SCM_RIGHTS` share its watch set and read cursor. Use separate
instances for independent observers. Readiness, read access and watch control
can be delegated independently.

## Which events to use

| Event | Meaning |
| --- | --- |
| `IN_CREATE`, `IN_DELETE` | A name was added or removed. Also covers individual hard links. |
| `IN_MOVED_FROM`, `IN_MOVED_TO` | Match the two directory events with a nonzero cookie. They can straddle reads, be interleaved with other events or arrive on just one watched side. |
| `IN_MOVE_SELF` | The watched object moved. Its watch remains live. |
| `IN_ATTRIB` | Metadata changed, including permissions, ownership, ACLs, extended attributes and link counts. |
| `IN_OPEN`, `IN_ACCESS` | Open or successful data access, including directory enumeration. An isolated atime edit also counts as access. |
| `IN_MODIFY` | Data write, allocation, truncation or isolated mtime edit. Opening an existing file with `O_TRUNC` generates open then modify. Pathname `truncate` generates modify alone. |
| `IN_CLOSE_WRITE`, `IN_CLOSE_NOWRITE` | The last reference to an open description went away. Write refers to the access mode, even if the file was never changed. |
| `IN_DELETE_SELF` | The inode was retired. Open files can delay this beyond the last unlink. |
| `IN_UNMOUNT`, `IN_IGNORED` | Last mount publication withdrawn, or watch retired. Unmount and final deletion retire the watch automatically. |
| `IN_Q_OVERFLOW` | Events were lost anywhere on this instance. `wd` is -1. Reconcile every affected subscription. |

`IN_ALL_EVENTS` selects the twelve ordinary event bits. `IN_MOVE` and
`IN_CLOSE` select their respective pairs. `IN_ISDIR` qualifies directory
events. As in Linux, it is absent on move-self and delete-self.

| Registration option | Effect |
| --- | --- |
| `IN_ONLYDIR` | Require a directory, otherwise `ENOTDIR`. |
| `IN_DONT_FOLLOW` | Watch the final symlink itself. Intermediate components still follow normal lookup rules. |
| `IN_MASK_ADD` | Merge flags and events with an existing registration. Without this flag, adding an alias of a watched inode replaces the mask and returns its existing number. |
| `IN_MASK_CREATE` | Fail with `EEXIST` if the inode is already watched on this instance. Mutually exclusive with `IN_MASK_ADD`. |
| `IN_ONESHOT` | Retire after the first selected event. |
| `IN_EXCL_UNLINK` | Suppress subsequent activity through an unlinked name. |

## Authority and lifetime

Registration checks traversal and target read permission in the caller's
mount namespace. The notification descriptor needs `TU_RIGHT_IOCTL` for
watch changes. Limiting it to read and poll delegates an existing feed.
An event grants no right to open or modify the named object.

In capability mode use `tunix_inotify_add_watch_at(fd, dirfd, path, mask)`
from `<tunix/inotify.h>`. Supply a directory descriptor with
`TU_RIGHT_LOOKUP` and `TU_RIGHT_READDIR`. The usual confined walk rejects
absolute paths and escapes, including symlink escapes.

* Hard links and mount views of the same backing share an inode identity.
  Detaching one view leaves the other watches active. Final withdrawal
  separates the old generation before any later mount can publish.
* Watch a devfs directory for published names, including PTYs. Per-lookup
  aliases such as `/dev/fd/N` and generated hardware entries have no stable
  watch target and return `ENOTSUP`. Use the [device journal](device-management.md)
  to track hardware incarnations.
* Pathname exec and interpreter lookup report one open, access and close on
  successful image acquisition. The immutable VM image can live longer.
  Executing through an existing FD reports access on that description.
* This interface observes VFS operations. Dirtying mapped memory, page faults,
  writeback and direct service traffic do not produce file I/O events.
  A mapping can keep an open description alive after `close`. When the last
  reference is a mapping, expect the close event when the VM reaper drops it,
  possibly after `munmap` has returned.

## Loss and recovery

Adjacent identical unread events can coalesce. Never count writes from the
number of events. A full queue or failed queue allocation inserts one
preallocated overflow marker until the reader consumes it. This cannot
fail the underlying filesystem operation.

After a loss, discard unmatched move cookies. Revalidate watched identities,
enumerate again and reconcile changes that arrived during enumeration.
Rebuilding the instance is also valid. Watch before scanning to avoid
missing edits made during the scan.

| Consumer | Recovery |
| --- | --- |
| GIO `GFileMonitor` | Rechecks monitored directories and hard-link watches, then signals a change so clients can refresh their views. During normal delivery, a save by rename reattaches the direct file watch to the replacement. |
| Qt `QFileSystemWatcher` | Rechecks every registered pathname, reports surviving paths and retires missing or replaced ones. Distinct names can share one underlying watch. |

## Inspect changes from the shell

The demo includes `inotify-tools`, `libinotifytools0` and its development
headers. Run these commands in the foreground. Use a second terminal to
make changes in the watched directory.

```sh
inotifywait -m -e create -e delete -e move /home
inotifywatch -t 10 -e open /home
```

The first streams names and events until interrupted. The second summarizes
opens over ten seconds. For long-running monitoring use a supervisor and
redirect the output. The port omits daemon mode and syslog. Tunix does
not implement fanotify or permission interception.

## Cost and tuning

Unwatched operations sample an inode mask and, for file I/O, a per-backing
directory mask. A matching parent gets a copied name under a short alias
lock. Dispatch holds no alias lock. Watches keep cache identity stable
without pinning data pages, an open file or a mount view.

Each instance indexes watches by number and by inode plus publication
generation. Delivery follows the inode's subscriber list. Queue storage
grows in charged chunks, recycles one drained chunk and releases the rest.
A reader reserves whole records under the instance mutex, drops the mutex
for the checked copy, then consumes the copied prefix. A copy fault leaves
that prefix readable.

| Sysctl under `fs.inotify.` | Default and effect |
| --- | --- |
| `max_user_instances` | 128 per creating effective UID. Admission failure returns `EMFILE`. |
| `max_user_watches` | One percent of managed memory divided by one mark plus two inode structures, clamped to 8,192–1,048,576. Admission failure returns `ENOSPC`. |
| `max_queued_events` | 16,384 ordinary events per instance, captured at creation. Zero forces loss signaling. |
| `instances`, `watches`, `queue_bytes` | Read-only live counts and allocated chunk bytes, including retained spares. |
| `overflows`, `coalesced` | Cumulative loss episodes and merged events. |

The three limits accept 0 through `INT32_MAX`. Lowering a UID limit leaves
existing objects intact. Passing a descriptor never transfers its charges
to another UID. Kernel metadata budgets also apply.

## Reproduce the checks

Run one VM at a time. The same C probe exercises both Linux and Tunix.
The guest adds capability, quota, cache pressure, unmount, tool and toolkit
checks. Both disk tests include a separate FAT32 volume.

```sh
make -j32 test-inotify-linux
make -j32 test-inotify IOMMU_TEST_VENDOR=amd
make -j32 test-inotify-uefi ROOT_FS=ext2 IOMMU_TEST_VENDOR=intel
make -j32 benchmark-inotify-linux
make -j32 benchmark-inotify IOMMU_TEST_VENDOR=amd
```

The toolkit test replaces a watched INI file with one of the same length and
modification time. It checks that Qt reads the new value on notification
and preserves other processes' updates when writing back an unrelated key.

The guest benchmark records raw trials for hot reads, unrelated watches,
direct watches, open/close pairs and packed drains. It also measures time
from the start of a read on the watched file to a blocking monitor receiving
the event. Set `SERVICE_BENCH_VCPU_CPUS` and `SERVICE_BENCH_HELPER_CPUS`
for the [host topology](amd-validation.md).

### Cost on a cached ext4 file

The Ryzen 9950X comparison alternated the kernel at `6ab6f86` with the
notification kernel. Each boot used the same ext4 image and executable,
production LTO, 8 GiB and two KVM vCPUs on host CPUs 1 and 2. The table
shows the median of three per-boot medians. Each boot took seven trials of
30,000 reads or 4,000 open/close pairs.

| Operation | Earlier kernel | With notifications |
| --- | ---: | ---: |
| One-byte `pread`, no watches | 1,015 ns | 1,024 ns |
| Open and close, no watches | 2,200 ns | 2,187 ns |
| `pread`, another directory watches names | — | 1,020 ns |
| `pread`, another directory watches all events | — | 1,033 ns |
| `pread`, repeated accesses coalesced on the file | — | 1,069 ns |
| Open and close, parent receives both events | — | 2,331 ns |
| Drain 8,000 queued records | — | 8 ns per event |

Both unwatched differences were smaller than the spread between boots.
The watched open/close test timed publication separately from draining the
queue. The drain cost measures a packed batch, with the destination already
resident.

### Delivery to a waiting reader

After 64 warmups each run timed 1,024 single-event deliveries, from just
before `pread` until the monitor's blocking read returned. The producer
waited 200 µs outside the timed interval to let the reader park. Guest
threads remained scheduler-managed. QEMU helpers ran on CPUs 0, 8, 16 and 24.
The guest reported validated common TSC and native MWAITX in every run.

| vCPU placement | Runs | Median | 99th percentile |
| --- | ---: | ---: | ---: |
| Same last-level cache, CPUs 1 and 2 | 3 | 3.85 µs | 4.09 µs |
| Separate last-level caches, CPUs 1 and 9 | 1 | 6.36 µs | 7.36 µs |

Each column uses the median of the per-run statistics. This measures delivery
to the reader, before toolkit dispatch or repaint. The Linux target runs
directly on the build host's filesystem. Use the paired Tunix boots to
isolate the cost of adding the hooks.

For the reference behavior see the
[Linux inotify manual](https://man7.org/linux/man-pages/man7/inotify.7.html),
[Linux registration and limits](https://github.com/torvalds/linux/blob/v6.12/fs/notify/inotify/inotify_user.c)
and [VFS event hooks](https://github.com/torvalds/linux/blob/v6.12/include/linux/fsnotify.h).
