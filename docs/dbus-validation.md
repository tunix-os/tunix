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
