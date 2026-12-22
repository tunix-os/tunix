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
| `HOST_THP` | `inherit` or `off`. The Linux and Tunix runs both record [emulator backing](vm-compression-validation.md#host-backing-and-zero-fill) outside the measurement. |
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

The 2026-12-22 run used four KVM vCPUs, 8 GiB of RAM, the Quickshell
session and a fresh 16 GiB ext4 image. External networking and host
forwarding were disabled.

| Check | Observed result |
| --- | --- |
| Production boot | Both kernel slides active, `vm.thp.enabled = 2`, graphical login and terminal ready. |
| Resource account and identity | `memory.max=134217728`. GNU `id` ran with the original UID. |
| File creation as root | `confine --read-only-paths` denied `touch` on a new temporary path. No file appeared. Unrestricted `touch` succeeded on the same path. |
| In-guest GCC 15.2 | A program built against the installed headers verified its network ceiling, mapped a 2 MiB memory file, applied `MADV_HUGEPAGE` and read the final byte back by descriptor. |
| Shutdown | Services retired, filesystems closed cleanly and `demo-check` passed. |

## Ryzen 9950X KVM results

Production LTO with native MWAITX, Q35 and AMD IOMMU. Two vCPUs used
`1,2`. Eight used `1,2,3,4,9,10,11,12` across two LLCs. Each guest had
8 GiB except the twelve-worker case, which used 16 GiB. Thirteen Tunix
trials and five Linux trials. Times below are microseconds per round trip.

| Workers / vCPUs | Tunix direct p50 / p99 | Tunix mediated p50 / p99 | Linux p50 / p99 | Thread CPU per RPC, direct / Linux |
| --- | ---: | ---: | ---: | ---: |
| 1 / 2 | 0.68 / 0.74 | 7.46 / 9.02 | 1.37 / 2.06 | 1.50 / 1.46 |
| 4 / 2 | 11.60 / 76.42 | 29.35 / 61.97 | 3.74 / 6.99 | 5.75 / 1.98 |
| 4 / 8 | 0.70 / 11.57 | 15.15 / 29.48 | 1.33 / 2.27 | 2.14 / 1.59 |
| 12 / 8 | 0.92 / 72.47 | 28.76 / 101.50 | 2.21 / 7.43 | 3.47 / 2.19 |

The table above uses 64-byte messages. Short bursts can hide long waits.
Four workers sharing two vCPUs had individual trial medians from 0.68 to
24.44 µs. Their median total time was 68.19 ms for 16,384 round trips,
versus 128.84 ms mediated and 16.43 ms on Linux.

| Workers / vCPUs | 64 KiB p50, direct / mediated / Linux | Mixed p50, direct / mediated / Linux |
| --- | ---: | ---: |
| 1 / 2 | 4.40 / 16.94 / 4.57 | 0.68 / 7.65 / 1.34 |
| 4 / 2 | 26.11 / 71.11 / 10.47 | 13.09 / 26.91 / 3.75 |
| 4 / 8 | 5.23 / 37.02 / 5.18 | 0.92 / 13.48 / 1.46 |
| 12 / 8 | 17.29 / 100.84 / 8.13 | 0.94 / 36.32 / 2.97 |

### Placement and backing checks

The following reruns use four workers. Each entry gives p50 / p99 in
microseconds for a 64-byte round trip. The two 8 GiB runs use five trials
per guest. The other configurations use three. The split pair uses host
CPUs 1 and 9. The 32 GiB guest spans both LLCs.

| Guest configuration | Tunix direct | Tunix mediated | Linux |
| --- | ---: | ---: | ---: |
| 8 GiB, two CPUs on one LLC | 0.76 / 83.44 | 29.30 / 55.81 | 3.83 / 6.79 |
| Same pair, `HOST_THP=off` | 0.68 / 85.57 | 32.01 / 68.38 | 4.57 / 8.43 |
| 16 GiB, split pair | 0.94 / 102.23 | 40.21 / 89.86 | 6.00 / 13.35 |
| 32 GiB, eight CPUs | 0.69 / 19.12 | 13.09 / 24.01 | 1.36 / 2.34 |

Separate runs covered Intel IOMMU emulation with UEFI, and six workers
sharing 256 MiB. TVVT passed with EGL and Pixman on 16 GiB. Both completed
the 16 callbacks, visible tile check and two rounds of 24-job compilation.
These are virtual-machine results.

### Where time goes

The original four-worker instrumented run on two CPUs counted about
one parent park per short exchange. A fixed four-wait probe increased
median latency there from 29.81 to 40.53 µs. With eight CPUs it cut
the median from 15.02 to 0.69 µs. The [adaptive wait](unix-direct.md)
backs off after misses and extends a wait when a peer is already copying.

A blocked direct reader now parks without a cursor claim and resumes the
copy in userspace. On two CPUs with four workers, the 64-byte phase fell
from 105.71 to 68.19 ms. The p99 rose from 61.51 to 76.42 µs. An isolated
notification cost 710 ns with the scalar ABI and 774 ns with the versioned
record under BIOS. Under UEFI the figures were 696 and 777 ns.

A separate three-trial counter check at each of the four placements
measured 97.08–97.19% of ordinary bytes consumed directly. A descriptor
can temporarily seal the direct direction while the kernel preserves
the order of ancillary data and subsequent writes.

Active peers can exchange short messages quickly. Scheduling after a
missed handoff remains expensive. Linux has much tighter tails and
generally lower CPU cost, especially on contended streams and large
transfers. The Linux 7.3.10-jbox3-xanmod2 kernel was built with PTI
disabled. Its benchmark process reported no active shadow stack. Tunix
retained KPTI and mandatory shadow stacks. These are whole-system
comparisons. They do not isolate the cost of any particular protection.

See [VM qualification](vm-compression-validation.md) for first-touch,
sparse, compression, application and cache measurements.
