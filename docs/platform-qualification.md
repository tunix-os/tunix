# Multiprocess application qualification {#platform_qualification}

Run this workload when changing memory, process creation, scheduling,
IPC or the runtime loader. It models a desktop application with isolated
workers. Each measured round trip includes a request and an equally sized
reply. The two processes may need to wake each other.

## Reproduce a comparison

Use the [development setup](development.md) and the pinned KVM build. Choose
physical cores and helper threads for the actual host. These examples use
two cores sharing an LLC on the development Ryzen 9950X.

```sh
make -j32 benchmark-platform PLATFORM_TRIALS=7
make -j32 benchmark-platform-uefi IOMMU_TEST_VENDOR=intel
make -j32 benchmark-platform-linux PLATFORM_TRIALS=7
```

| Option | Effect |
| --- | --- |
| `PLATFORM_WORKERS` | Number of streams. One network worker, then one renderer, then content workers. Default 4. |
| `PLATFORM_MEMORY_MIB` | Guest RAM in MiB. Default 8192. Use a smaller size only for pressure tests. |
| `USERLAND_BENCH_VCPUS` | Ordered physical thread IDs for guest CPUs. Default `1,2`. |
| `USERLAND_BENCH_HELPERS` | Disjoint set for emulator helpers. Default `0,8,16,24`. |
| `HOST_THP` | `inherit` or `off`. The Linux and Tunix runs both record emulator backing outside the measurement. |
| `PLATFORM_RESULTS` | Output directory. Give separate campaigns different paths. Each boot type has its own subdirectory with serial, placement and `summary.json`. |
| `PLATFORM_LINUX_KERNEL` | Optional readable local Linux kernel with matching modules. Requires a static BusyBox, `cpio` and the host C toolchain. |

Run one guest at a time on an otherwise quiet host. The Linux target builds
the same C sources for Linux and boots a temporary initramfs. It takes the
x86 options from the SDK. No host volume is shared with the guest.

## What each run verifies

| Part | Behavior |
| --- | --- |
| Setup | Create a sealed 16 MiB memory file, initialize a pixel pool, launch workers and wait for a ready message from every distinct child. |
| Tunix launch | [Confined workers](confinement.md) receive an explicit socket, stderr and fixed library sources. They must fail ambient lookup and fork. Only the network worker may open network sockets. Only content workers get JIT publication. |
| Memory | Map the same read-only data into each worker. Check large-page and sparse mappings, a partial discard, zero-fill, relocation and compressed-page restoration. |
| Runtime | Load and unload a DSO with thread-local state. Check that the next load starts with fresh state. |
| Protocol | Verify request and reply contents, descriptor order, seals and close-on-exec. Check direct producers, disabled transport controls and [workload charges](workload-resources.md) for each job and the enclosing application. |
| Shutdown | Read per-worker statistics, close both ends, wait for successful exits and verify the guest disk. |

Linux uses fork and exec. It does not perform Tunix launch-policy checks.
Both sides use UDP loopback inside the guest. Startup costs and optional
profiling counters are separate from the timed exchanges.

### Timing boundaries

The supervisor runs one request thread per stream. Thread startup, scratch
allocation, 128 warmups, sorting and statistics transfer are outside the
measurement. Every thread waits for its own response before sending again.

| Phase | Exchanges per stream | Work included |
| --- | ---: | --- |
| Ping | 4096 | 64 bytes each way. |
| Bulk | 256 | 64 KiB each way. |
| Mixed | 1024 | 64 B, 4 KiB and 64 KiB. Every 64th request sends a descriptor and triggers a DSO reload plus role-specific work. The midpoint requests pageout and verifies restored data. |

Latency runs from just before the first send through receipt of the complete
response. The client checks the result after taking the end timestamp.
Wall time covers the whole parallel phase, including checks. CPU time sums
both ends' thread clocks, including copying and checks. It excludes other
processes such as `network-srv` and separate kernel workers.

The driver alternates which Tunix transport runs first. It rejects missing
or duplicate measurements. Percentiles combine the streams within one
trial. The summary reports the median of each metric across trials.

The `stream` counter includes the ordinary request and reply bytes, warmup,
ready message and CPU totals. It excludes the one-byte `SCM_RIGHTS` markers
and the final statistics exchange. `sent` and `received` count userspace
publication and consumption respectively. Divide each by `stream` to measure
coverage. A kernel reader can finish a direct publication from the same ring.

## Desktop and competing compilation

```sh
make -j32 benchmark-platform-tvvt TVVT_NATIVE_RENDERER=egl \
  PLATFORM_MEMORY_MIB=16384 \
  USERLAND_BENCH_VCPUS=1,17,2,18,3,19,4,20,5,21,6,22,9,25,10,26,11,27,12,28,13,29,14,30
```

This boots TVVT with Quickshell and the native GNU tools. Supply the
usual saved GNU products. A separate application group runs repeated
parallel compilation and linking, one job per guest CPU. The program
starts after one successful round and checks that another round finishes.

Only the parent opens a Wayland connection. The renderer writes a new
frame into one of two shared slots. The client waits for buffer release
before reuse. The fixture requires 16 frame callbacks. After the timed
phase, the client holds the last frame until the host sees its distinctive
stripe through QEMU and sends Alt+F4. A missing stripe or close request
fails the run. This checks composition independently of callback delivery.
Physical display latency remains unmeasured.

## Full desktop check

Use a disposable [demo image](../README.md). The demo target recreates
its disk on each launch. Run the following inside the guest after a
graphical login.

```sh
sysctl vm.thp.enabled
workload run --memory-max 128M -- workload show
workload run --memory-max 128M -- confine --no-network --read-only-paths -- /usr/bin/id
```

Verify the effective UID with `id`. Compare a write to a fresh path in a
writable temporary directory with the same command under
`confine --read-only-paths --`. Only the unrestricted command should create
a file. Check the result from outside the confined process. A successful
launch alone does not verify the restriction.
