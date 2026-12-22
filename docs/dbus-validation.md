# D-Bus and desktop qualification {#dbus_validation}

The [Unix stream](unix-direct.md) tests isolate the transport. The
[desktop bus](desktop-bus.md) tests include two clients, a real broker,
policy and application callbacks. A payload that crosses no kernel queues
can still require a wakeup at each hop.

## Reproduce

Run each target separately. The examples use the CPU numbering of the
[9950X development host](amd-validation.md). Check topology, KVM and native
wait support before selecting CPUs. Keep builds and other guests off the
measurement host during a run.

| Command after `make -j32` | What it checks |
| --- | --- |
| `test-unix-sockets` and `test-unix-sockets-uefi` | Ordinary clients, direct/mediated ordering, credential changes, descriptor transfer, poll, shutdown, lifetime and budget exhaustion |
| `test-dbus-tools` | Host checks for complete workloads, counter totals and matching CPU placement |
| `test-dbus` and `test-dbus-uefi` | System and session brokers, EXTERNAL authentication, policy, activation, inherited FDs, GDBus, QtDBus, pipe transfer, incomplete control records and recovery |
| `test-dbus-desktop TVVT_NATIVE_RENDERER=pixman IOMMU_TEST_VENDOR=amd` | Private login bus, Quickshell applets and USB media in a full TVVT session |
| `test-dbus-desktop TVVT_NATIVE_RENDERER=egl IOMMU_TEST_VENDOR=intel` | Same test on the accelerated renderer and a different IOMMU |
| `benchmark-dbus` | A fresh private bus for each transport. Set `DBUS_REVERSE=1` to swap run order. |
| `test-gvfs-linux` | Run the event counter fixture on the Linux host |
| `test-gvfs` and `test-gvfs-uefi` | GIO, XDG state, virtual locations, service recovery and removable storage |
| `test-gvfs-desktop` | Same ordinary-user TVVT test as `test-dbus-desktop`, including direct GIO volume operations |
| `benchmark-gvfs` | GMainContext, settings, storage discovery, directory scans and archive indexes |

The D-Bus targets also inspect the staged ELF files before boot. They
check shadow stack markings, segment permissions and relocation hardening.
They require the selected port to import the native socket, epoll and
device observation entry points it needs. These checks catch silent changes
in upstream feature detection even if basic message delivery still works.

For counter collection use a separate profile. The following examples
pin two guest CPUs to separate cores sharing one LLC. Repeat with `1,9`
for split LLCs and `1,17` for SMT siblings.

```sh
make -j32 test-unix-sockets BUILD_DIR=build/bus-perf LTO_DEFAULT=1 \
    UNIX_SOCKET_BENCHMARK=1 SCHED_WAKE_PROFILE=1 \
    SERVICE_BENCH_VCPU_CPUS=1,2 SERVICE_BENCH_HELPER_CPUS=0,8,16,24
make -j32 benchmark-dbus BUILD_DIR=build/bus-perf SCHED_WAKE_PROFILE=1 \
    SERVICE_BENCH_VCPU_CPUS=1,2 SERVICE_BENCH_HELPER_CPUS=0,8,16,24
python3 tools/dbus_linux.py --cpus 1,2 --output build/bus-linux
```

The Linux command needs a C compiler, pkg-config, libdbus development files,
`dbus-daemon` and `dbus-broker-launch`. Use `--only daemon` or `--only broker`
for one provider. It uses private sockets and leaves the host buses alone.
The Tunix runner saves the serial trace, command, affinity and `samples.json`
under `BUILD_DIR/busybox-root/dbus-<cpu>-<cpu>[-reverse]/`. Timing fields
are nanoseconds and RSS is in bytes. Omit `SCHED_WAKE_PROFILE` to check a
production build without the optional kernel counters.

### Sweep synchronous payload sizes

Add `DBUS_SWEEP=1` to `benchmark-dbus` to run only the size sweep. The
output directory gains a `-sweep` suffix. Use `--sweep` with both
`tools/dbus_linux.py` and `tools/dbus_report.py`, keeping the Linux output
in a separate directory from regular runs.

Each private bus serves the same two clients throughout the sweep. At
each power of two from 1 byte through 256 KiB, warm up with 32 calls and
time 1,024 calls with one request outstanding. Size counts the byte array
in each direction, excluding D-Bus headers. Timing starts before constructing
the request and ends after verifying the complete reply. The report shows
median, p95 and p99 round-trip latency for each size.

### Compare runs

Pass the files for **one CPU placement** to the reporting tool. Include
`-reverse` after repeating the Tunix run with `DBUS_REVERSE=1`. The Linux
files are optional. Keep each file next to its affinity report.

```sh
python3 tools/dbus_report.py \
    build/bus-perf/busybox-root/dbus-1-2/samples.json \
    build/bus-perf/busybox-root/dbus-1-2-reverse/samples.json \
    build/bus-linux/linux-daemon.json build/bus-linux/linux-broker.json
```

The report checks workload sizes, negotiated transport and CPU placement.
It totals the three participants' counters before computing rates and
taking the median across runs. Keep the kernel profiles separate. A dash
indicates that the platform or profile did not expose a counter.

## Ryzen 9950X, 2026-12-18

The Tunix guest used KVM, 8 GiB, two vCPUs, MWAITX, AMD-Vi, LTO and wake
profiling. Each CPU pair ran four times, twice in each transport order.
Both transports used D-Bus 1.16.6 with the same policy. Numbers are
medians of the per-run statistics.

Native Linux ran the same client workload twice per CPU pair with libdbus
1.16.2 and either dbus-daemon 1.16.2 or dbus-broker 37. All participants
were restricted to that pair. The host differs in kernel, library and
virtualization overhead. Compare the two Tunix columns to isolate the
transport change.

### Established Unix sockets

One thread alternated one complete write and one complete read on already
connected sockets. It warmed each connection, rotated the run order and
took the median of seven batches of 4,096 transfers. These numbers exclude
broker routing, connection setup and peer scheduling.

| Bytes | Pair, direct | Pair, mediated | Pathname, direct | Pathname, mediated |
| ---: | ---: | ---: | ---: | ---: |
| 64 | 76 ns | 2,013 ns | 76 ns | 2,067 ns |
| 4,096 | 125 ns | 2,196 ns | 116 ns | 2,346 ns |
| 65,536 | 1,269 ns | 8,233 ns | 1,256 ns | 8,485 ns |

`test-unix-sockets UNIX_SOCKET_BENCHMARK=1` compares four connections.
These measurements used two KVM vCPUs in one LLC on the 9950X, LTO,
8 GiB, BIOS and AMD-Vi. The pair control disables the offer before first
use. Each transfer includes a write and a read of the same hot bytes.
Separate worker tests cover exec handoff and wakeups.

### Latency and throughput

Synchronous calls echo a 64-byte body through a second process, 2,048
times. Each latency cell gives p50 / p95 / p99 round-trip microseconds.
The burst workload sends 4,096 calls at depth 64.

| Placement | Direct | Mediated | Linux daemon | Linux broker |
| --- | ---: | ---: | ---: | ---: |
| Same LLC | 29.5 / 37.8 / 41.3 | 42.9 / 51.3 / 59.1 | 14.1 / 14.5 / 16.3 | 10.4 / 10.9 / 13.7 |
| Split LLC | 41.0 / 44.2 / 49.1 | 58.1 / 63.2 / 65.7 | 15.9 / 16.3 / 17.4 | 13.8 / 15.0 / 17.7 |
| SMT siblings | 34.6 / 38.5 / 41.6 | 51.9 / 57.6 / 59.3 | 16.2 / 16.3 / 18.0 | 14.9 / 15.2 / 16.6 |

| Same-LLC workload | Direct | Mediated | Linux daemon | Linux broker |
| --- | ---: | ---: | ---: | ---: |
| CPU µs per synchronous call, all three processes | 38.17 | 57.51 | 15.22 | 11.98 |
| Burst, thousands of calls/s | 102.37 | 60.08 | 136.76 | 194.65 |
| Echo 256 KiB, median µs | 122.90 | 227.78 | 273.98 | 210.43 |
| Echo with a pipe FD, median µs | 56.01 | 59.87 | 16.50 | 12.96 |
| Broadcast through 8 subscribers, median µs | 36.79 | 83.28 | 23.13 | 17.45 |
| Broadcast through 32 subscribers, median µs | 115.16 | 301.41 | 79.62 | 62.88 |
| Echo while a subscriber has 1 MiB pending, median µs | 33.15 | 46.43 | 13.84 | 10.69 |
| Echo alongside 2,048 idle peers, second round, median µs | 30.72 | 48.29 | 36.45 | 10.57 |

For 256 KiB transfers, the same-LLC per-run medians
ranged from 120 to 190 µs direct and 218 to 302 µs mediated. Broadcast
timing ends after the last subscriber drains its signal. The slow-subscriber
case checks that a healthy peer can still complete calls, then verifies
the entire backlog in order.

### Payload sweep

A separate sweep using the same placements and repetition counts gave these
same-LLC medians in microseconds. The kernel queue column uses a fresh
Tunix bus with direct enrollment disabled.

| Payload | Tunix direct | Tunix kernel queue | Linux daemon | Linux broker |
| --- | ---: | ---: | ---: | ---: |
| 1 B | 29.38 | 43.34 | 14.16 | 10.30 |
| 64 B | 29.28 | 42.62 | 13.68 | 10.28 |
| 1 KiB | 29.58 | 43.06 | 13.98 | 10.59 |
| 4 KiB | 36.02 | 66.98 | 17.71 | 13.55 |
| 32 KiB | 54.07 | 117.59 | 40.92 | 25.83 |
| 64 KiB | 64.19 | 140.29 | 70.86 | 51.61 |
| 128 KiB | 79.01 | 188.34 | 136.78 | 101.01 |
| 256 KiB | 121.81 | 234.49 | 263.50 | 194.51 |

Direct transport had lower median, p95 and p99 latency at all 19 sizes
on same-LLC cores, split-LLC cores and SMT siblings. Keep it enabled for
eligible streams regardless of payload size. At 64 B the direct path took
about nine syscalls and four wake dispatches across the three processes
per echo. The kernel queue took 17 and eight respectively.

These measurements compare warmed connections. They exclude setup costs
and do not measure switching queues midstream. The [ordering rules](unix-direct.md)
still require mediation for operations such as descriptor passing.

### Where the time and memory go

| Measurement on the same LLC | Direct | Mediated |
| --- | ---: | ---: |
| Warm peer-to-peer libdbus signal, mean µs | 3.50 | 8.54 |
| Syscalls over 4,096 such signals | 0 | 16,384 |
| Syscalls per synchronous round trip through the broker | 9.0 | 17.0 |
| Payload I/O syscalls per synchronous round trip | 0 | 12.0 |
| Bytes returned by mediated payload I/O per round trip | 0 | 1,344 |
| Wake dispatches per synchronous round trip | 4.00 | 7.76 |
| Syscalls per call at depth 64 | 0.86 | 6.19 |
| Broker RSS with 128 idle peers | 6.25 MiB | 2.21 MiB |
| Broker RSS with 2,048 idle peers | 65.72 MiB | 16.69 MiB |
| Broker RSS after the second 2,048-peer teardown | 3.84 MiB | 2.80 MiB |

The peer control uses two authenticated libdbus endpoints on one thread.
It alternates sending and receiving one signal at a time without a broker
or a reason to sleep. Counters exclude the sampler itself. A profiled run
fails if this direct control enters the kernel or its mediated counterpart
reports no syscalls. The other rows include the broker. Byte counters measure
I/O return values and exclude copies inside each process.

- **Ordinary files.** Selecting the binding protocol once in the kernel
  reduced the first read of `/etc/passwd` from five entries to two. A
  subsequent read still took one. The dispatch cache in shared libc fell
  from 29,568 to 9,728 bytes of TLS per thread.
- **Active peers.** The separate socket test exchanged 1,024 sequences
  of ready poll, receive and send with zero measured kernel entries.
  The two processes primed both queues so neither side needed to park.
  A separate epoll test checks the byte order of two libc writers and
  one raw syscall writer sharing a stream.
- **Sleeping peers.** Synchronous D-Bus exchanges still paid for about
  five waits and four wake requests across client, broker and echo server.
  Native Linux remained faster for small calls. Burst traffic amortized the
  scheduling cost.
- **Memory.** RSS includes aliases of shared pages. All 2,048 direct peers
  enrolled in both rounds. After retirement the process retains at most
  two private frames for old addresses. No broker CPU time was observed
  in the 250 ms idle windows. Longer idle periods were not measured.
- **Pressure.** The socket fixture reduces wired IPC budgets on a disposable
  guest. It tests fallback, retention of unread bytes, shrinking an empty
  window and regrowth after the budget is restored.

## Desktop and recovery

The two UEFI profiles ran as an ordinary login. The media test attaches a
disposable ext4 USB filesystem, denies a request, rejects a symlink target,
approves read-only and writable mounts, observes a busy unmount, releases
the mount and checks the filesystem on the host. Replug must create a fresh
identity. Unplugging during a prompt must cancel the request.

The activation test opens descriptor 8192, lowers the soft descriptor limit
to 512, then verifies that the session launcher closes the descriptor before
executing the broker. It repeats that check from broker to activated service.
The service also verifies that it sees the public Wayland display name
without the login's private descriptor numbers.

The panel test replaces and closes a notification, invokes its action,
activates a tray item and controls an MPRIS player. It also removes a
provider and kills the session broker. A second outage deliberately holds
the bus down beyond the panel restart delay. The terminal and panel must stay
available during that interval and notifications must work after recovery.

| Renderer and load | Tray | MPRIS | Notification |
| --- | ---: | ---: | ---: |
| Pixman, idle | 3.87 ms | 3.81 ms | 3.58 ms |
| Pixman, CPU and disk | 4.31 ms | 4.70 ms | 13.82 ms |
| EGL, idle | 1.07 ms | 0.80 ms | 1.45 ms |
| EGL, CPU and disk | 2.82 ms | 3.50 ms | 3.91 ms |

Each cell is a single functional timing sample from compositor button-release
dispatch to the application callback on the guest monotonic clock. The loaded
checks run after both broker restarts, with one competing compute task and
one writer doing `fdatasync`. Input injection, button hold and host screenshot
polling are outside the interval.
These samples establish responsiveness under contention. They cannot rank
renderers or estimate tail latency.

### Production demo

A separate LTO build ran `make -j32 demo TPKG_BINARY_ONLY=1` on a
disposable 16 GiB ext4 image. The default Quickshell desktop owned the
notification and tray names. The system bus and the login bus were separate.

1. Verify `sv status dbus udisks2 sshd`. Query the system bridge's block
   objects with the [GDBus example](desktop-bus.md#try-it).
2. In a disposable root session, stop the broker abruptly with
   `sv kill dbus`. Wait for runit to restore the system services.
3. Repeat the block query and list the login bus names. The same two block
   identities were present, and the session services remained registered.
4. Shut down normally. QEMU reported ACPI shutdown. The read-only host check
   `python3 tools/root_image.py check --image PATH` confirmed a clean root.

## Desktop file services

The [GIO and GVfs](gvfs.md) suite checks 26 target ELF images, then runs
the applications and activated daemons in a production guest. It passed on
BIOS with AMD-Vi and ext4, and on UEFI with VT-d and both ext4 and ext2.
The second drive holds a disposable FAT32 partition. Host checks run after
the guest powers off.

| Scenario | Required result |
| --- | --- |
| Missing session bus | Local GIO works without a broker |
| Restart the login bus | The configured folder, file association, settings and annotations persist |
| Kill the GVfs manager and metadata writer | Fresh clients can browse and read the last acknowledged note, then update it |
| Kill the projection helper | GIO stays usable. A restarted helper exports the archive through a fresh POSIX path. |
| Same-timestamp trash and restore | Both subscribers receive events. Cancelling one leaves the other live. Restored bytes match. |
| Remount or replace | A note follows its FAT32 volume. A replaced archive at the same path cannot serve the old index. |
| Graphical login | A terminal handler preserves literal filenames. The USB tests exercise cancellation, confirmation, busy mounts and stale handles. |

### Measurements

Run each placement separately and retain the output directory between runs.
The target records the timing rows, actual CPU placement, QEMU command,
serial log and filesystem check under `GVFS_DIR/benchmark-gvfs-VENDOR/`.

```sh
make -j32 benchmark-gvfs BUILD_DIR=build/gv-perf ROOT_FS=ext4 \
    IOMMU_TEST_VENDOR=amd SERVICE_BENCH_VCPU_CPUS=1,2 \
    SERVICE_BENCH_HELPER_CPUS=0,8,16,24
```

The Ryzen 9950X host ran one KVM guest at a time with two vCPUs, 8 GiB,
LTO, native MWAITX and an AHCI root. The same-LLC column gives the median
of three boots on CPUs 1 and 2. CPUs 1 and 9 provided one split-LLC check.

| Workload | Same LLC | Split LLC |
| --- | ---: | ---: |
| Cross-thread main-context dispatch, median of 1,000 | 11.06 µs | 10.66 µs |
| Cross-thread dispatch, p99 | 12.96 µs | 13.33 µs |
| First monitor and volume query, one volume | 1.46 ms | 1.76 ms |
| Cached volume query, mean of 10,000 | 78 ns | 78 ns |
| GSettings enum read, mean of 10,000 | 1.01 µs | 1.01 µs |
| Names, types and sizes of 1,024 local files, local GIO / GVfs session | 5.53 / 5.62 ms | 5.66 / 5.94 ms |
| Also icons, content types and metadata, local GIO / GVfs session | 9.71 / 9.55 ms | 10.07 / 10.06 ms |

Each listing result is the median of nine warm scans. Fresh processes
alternate `GLocalVfs` and `GDaemonVfs` and verify the selected implementation.
Startup and warm-up are excluded. Both use native files. On a fresh account,
remembering an absent metadata store for one enumeration cut the same-LLC
detailed scan from 11.74 to 9.55 ms. These figures do not measure a populated
metadata journal or a file manager drawing thumbnails.

| Flat tar entries | Original mount | Indexed mount | Listing after indexed mount |
| ---: | ---: | ---: | ---: |
| 512 | 26.03 ms | 22.38 ms | 8.63 ms |
| 2,048 | 38.01 ms | 28.92 ms | 25.39 ms |
| 8,192 | 318.60 ms | 67.31 ms | 90.43 ms |

Mount time includes starting `gio mount`, activating the backend, parsing the
tar and building the directory tree. A per-directory name index replaces
repeated sibling scans. Listing still transfers each entry to the client.
The archive data was freshly generated in the guest and could be cached.
