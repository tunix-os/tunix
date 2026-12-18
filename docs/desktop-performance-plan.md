# Desktop interactivity roadmap (P0–P9)

The P track evaluates how quickly an ordinary application can act on input while
other work continues to make progress. Use the existing TVVT desktop from the
first run. Introduce each new workload early enough to measure it on the unchanged
scheduler. The table records the implementation and evidence gates for each
stage.
See [current scheduling policy](scheduler-plan.md), [interactive benchmarks](scheduler-interactive.md)
and [W9 graphics measurements](graphics-render-plan.md).
Use `SCHED_WORKLOAD_GROUPS=0` when reproducing P0–P6 flat-EEVDF
controls with the current build.

## Implementation and decision gates

| Stage | Implementation | Evidence to advance |
| --- | --- | --- |
| P0 · Baseline and fixtures | Run the existing Wayland key, visible-pixel, TVVT and PTY benchmarks. Extend the GLFW probe with event-driven and fixed-step game loops. Add a focused input client alongside a second, continuously redrawing window. | Reproduce idle, CPU-loaded and mixed pointer/key distributions across boots. Show that a controlled presentation delay is distinguishable from delay before the application callback. Establish control-to-control variance for both foreground latency and competitor progress. |
| P1 · Attribution and first desktop port | Trace event arrival, runnable transition, CPU selection, safe preemption decision, dispatch and callback. Build Geany and record a deterministic edit/scroll replay against an immutable project fixture with a parallel build in another workload. | Attribute a slow key to runnable delay, executing work, or a blocked dependency. Verify Geany's resulting document and viewport, and measure trace overhead. Save an ordinary-policy baseline before P2. |
| P2 · User controls | Implement fair weights, nice/renice, priority queries and independent per-thread auto/interactive/batch hints. Enforce UID and resource limits. Account the old policy before a live change. | Verify sustained shares, fork/exec semantics and permissions. Compare Geany and the game-loop probe under the ordinary default before trying explicit hints. |
| P3 · Automatic preemption | Refine short fair requests after genuine blocking. Preserve service debt, affinity, RT precedence and tickless operation. Compare local preemption, remote kicks and imminent ordinary selection. Add Chocolate Doom and Freedoom as a real game workload. | Measure ordinary editor and game threads under load, including background progress and IPI rates. Test yield/sleep loops. Record the game on the P0 control image or equivalent policy-disabled build before attributing a change to P3. |
| P4 · Scoped service and driver wakes | Bind enrollment to the event source, current owner and waiting worker. Coalesce repeated readiness, enforce source and CPU-local budgets, and retire grants on owner loss. Qualify input first. Package glmark2's Wayland/GLES2 backend and save the graphics control runs for P5. | Test flooding, competing sources and restarts. Require an end-user benefit before enabling a source. Confirm the selected GPU and record glmark2 scene progress while a foreground client receives input. |
| P5 · Asynchronous display | Move presentation waits off the compositor input loop. Specify buffer retirement across resize, output loss and driver restart. Evaluate an independent hardware cursor path separately. | Run the delayed two-window test and Geany over glmark2; check foreground p99, changed pixels, background frames and recovery. Compare presentation and cursor changes independently. P5 implementation can start after P1; collect the P4 graphics control before deciding its defaults. |
| P6 · Workload identity | Introduce accounted launch groups for users, services, applications and shell jobs. Carry membership through fork/exec and expose membership and CPU usage before enforcing shares. | Inspect Geany, its descendants, shell pipelines, parallel builds, multiple logins and restarted services. Verify group lifetime and reclamation. |
| P7 · Hierarchical fairness | Distribute fair time among runnable groups and their members, with CPU-local accounting and spare capacity available to peers. Qualify multicore accounting and migration separately. | Edit in Geany during identical builds at different job counts. Compare worker pools of 1, 8 and 32 threads, same-user and cross-user shares, least competitor progress and uncontended throughput. |
| P8 · Synchronous dependency handoff | Trace a client blocked on an identifiable runnable service worker. Pass only its remaining latency allowance, with exact retirement on reply, cancellation or peer loss. | Demonstrate a production inversion and its removal, preserving syscall counts on shared-memory fast paths. Leave the mechanism disabled if the workloads reveal no qualifying path. |
| P9 · Production defaults | Repeat the workload matrix on same-LLC, split-LLC and SMT Ryzen placements and the four-core N100 where supported. Compare Linux guests on equivalent paths. | Publish per-boot distributions, throughput, misses and hardware coverage. Select or withdraw each policy independently. |

## Port and replay contracts

Build pinned, optional binary packages for the benchmark image through the normal
[ports workflow](ports.md). Cache them for reuse across kernel variants. Record
package revisions, fixture hashes and launch options with each result. A scheduler
comparison must keep the application binary and its configuration fixed within
each OS.

| Program | Port and fixture | Primary observation |
| --- | --- | --- |
| [Geany](https://github.com/geany/geany) | Use the existing GTK3 stack and upstream Scintilla editor. Replay typing, selection, scrolling, tab changes and a large-file open on a fixed source tree. Reset the document and preferences between runs. | Visible edit latency and build progress. Report warm editing and cold file-open separately. Use the instrumented probe for exact callback attribution. |
| [glmark2](https://github.com/glmark2/glmark2) | Build the Wayland EGL/GLES2 executable. Pin scene list, window size, duration and swap policy. Record renderer identity in both guests and flag software fallback. | Foreground key and frame tails alongside *completed background frames* per scene. This reveals when throttling the GPU competitor merely transfers the delay. |
| [Chocolate Doom](https://github.com/chocolate-doom/chocolate-doom) and [Freedoom](https://freedoom.github.io/) | Audit and package the required SDL components, then package engine and redistributable game data separately. Pin engine, WAD, map, audio mode and replay. Use a timedemo for repeatable engine load and a separate live-input run at normal game speed. | Frame or simulation pacing under contention, plus live input-to-action. Record audio coverage explicitly if the first profile uses silent playback. |

## P2–P3 qualification

The [scheduler model](scheduler-model.md) checks retained debt and request
time across live updates. `test-userspace` exercises the native interfaces
through libc, including negative nice values, group and UID selection,
`RLIMIT_NICE`, fork and exec inheritance, and actual CPU shares.
[Fair scheduling controls](scheduler-interactive.md#fair-scheduling-controls)

The live share test ran nice 0 and nice 5 on one guest CPU. The processes
received 451.66 and 146.94 ms of CPU time, a 3.07:1 ratio against the weight
ratio of 3.06:1.

`benchmark-desktop-doom` installs Chocolate Doom 3.1.0, Freedoom 0.13.0
and SDL2 2.32.10 as separate native packages. The fixture uses the Phase 1
IWAD, E1M1, fullscreen GLES2 and silent playback. The engine's opt-in trace
timestamps accepted turns and the first simulation command to apply them.
The host independently records changed game pixels through QEMU RFB. Each run
also plays the supplied `DEMO1` timedemo and checks that every CPU
competitor made progress during each workload.

```sh
make -j32 benchmark-desktop-doom IOMMU_TEST_VENDOR=amd \
    TVVT_W9_TUNING='kern.sched.short_bursts=0 kern.sched.wake_defer_ns=0' \
    TVVT_NATIVE_RESULTS=build/p23/doom-control
make -j32 benchmark-desktop-doom IOMMU_TEST_VENDOR=amd \
    TVVT_W9_TUNING='kern.sched.short_bursts=1 kern.sched.wake_defer_ns=50000' \
    TVVT_NATIVE_RESULTS=build/p23/doom-candidate
```

`DOOM_LOAD=idle` omits the CPU competitors. For the callback-only workload,
run `benchmark-wayland-keys` with the same sysctls, `TVVT_W9_LOADS=cpu`,
and separate results directories. The key fixture's `*-kicks.json` records
local requests, remote IPIs, reuse of outstanding IPIs and reuse of
scheduler timers during injection.

### P3 callback results on Ryzen 9 9950X

Each run used the same release/LTO image, 8 GiB of guest RAM, KVM with MWAITX,
and two vCPUs pinned to cores 1 and 2. Two scheduler-managed CPU workers ran
throughout each 192-press sequence. Press latency starts at the PS/2 IRQ entry
and ends at the client callback.

| Policy | p50 | p95 | p99 | Presses over 4 ms | Remote reschedule IPIs | Worker units/s, total |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Stock | 99 µs | 121 µs | 7.45 ms | 3 | 1,922 | 2.725 billion |
| Short-burst renewals | 106 µs | 113 µs | 2.34 ms | 1 | 2,451 | 2.734 billion |
| Short renewals + 50 µs timer reuse | 108 µs | 150 µs | 0.45 ms | 0 | 1,675 | 2.735 billion |

The last run used an existing scheduler timer for 882 ordinary remote
wakes. Worker progress varied by less than 0.4% across the three boots.

| Mixed pointer and keyboard | p50 | p95 | p99 | Presses over 4 ms | Remote reschedule IPIs | Worker units/s, total |
| --- | ---: | ---: | ---: | ---: | ---: | ---: |
| Stock | 110 µs | 6.02 ms | 9.82 ms | 32 | 5,131 | 2.566 billion |
| Short renewals + 50 µs timer reuse | 104 µs | 5.93 ms | 7.79 ms | 24 | 4,547 | 2.541 billion |

The mixed run reused the timer on 1,396 wakes. It reduced the far tail while
worker progress fell by about 1%. [P9](#p9-default-qualification) repeats
the controls across host placements.

### P3 game and editor replays

Both policies completed all 7,117 demo tics with two CPU workers and verified
12 live turns by their simulation commands and changed pixels. The timedemo
uses the same window and renderer without the live game's 35 Hz simulation pace.

| Policy | Timedemo FPS | RFB-observed live turn p50 | RFB-observed live turn p95 | Remote IPIs during the live sample |
| --- | ---: | ---: | ---: | ---: |
| Stock | 198.32 | 31.22 ms | 61.14 ms | 2,047 |
| Short renewals + 50 µs timer reuse | 230.43 | 31.13 ms | 61.36 ms | 3,490 |

These paired runs show similar visible response. The candidate completed the
timedemo faster, with more remote activity during the separate live replay
even after 955 timer reuses. CPU work progressed in every competitor in both
profiles. The 12 live turns establish functional coverage and a rough frame
timing comparison.

The separate GLFW 60 Hz probe missed zero ticks in both 64-press runs, with a
second redrawing client at 49.3 and 49.4 swaps/s. Guest IRQ-to-callback p95 was
51 and 47 µs. The candidate had one 2.54 ms callback outlier, and host
key-to-pixel p95 was 42.29 ms versus 38.30 ms on stock.

The Geany compile replay verified the saved edit with both settings. Host
key-to-pixel p50 stayed at 30 ms, and p95 was 59.10 ms on stock and 58.09 ms
with the candidate. Both runs completed one measured compile round. Pass the
same `TVVT_W9_TUNING` options to `benchmark-desktop-geany GEANY_LOAD=compile`
to reproduce the pair with the disposable root login.

## P4–P5 qualification

`benchmark-wayland-keys TVVT_W9_LOADS=glmark` stages the optional
`glmark2-es2-wayland` package. It runs the GLES2 `build` scene in a 640×480
window, looping one-second scenes with a reused context. The runner
requires a VirGL renderer and checks the scene counters at foreground entry
and exit. The counts describe glmark2's rendered frames. The output refresh
and visible pixels are measured separately.

The Ryzen 9 9950X runs used an 8 GiB KVM guest with MWAITX, a 1920×1080 output
and two vCPUs on host cores 1 and 2. QEMU helpers ran on the other LLC.
Each row measures 192 key presses after warm-up. IRQ-entry and application
timestamps are in the same guest clock domain.

| Profile | IRQ-to-callback p50 | p95 | p99 | Presses over 1 ms | Glmark2 frames |
| --- | ---: | ---: | ---: | ---: | ---: |
| Synchronous presentation, ordinary wakes | 96 µs | 1.49 ms | 2.23 ms | 17 | 9,053 |
| Synchronous presentation, scoped input wakes | 91 µs | 1.49 ms | 2.11 ms | 11 | 9,051 |
| Asynchronous presentation, ordinary wakes | 89 µs | 0.24 ms | 1.42 ms | 2 | 9,127 |
| Asynchronous presentation, keys and mouse motion | 91 µs | 0.28 ms | 1.55 ms | 3 | 10,870 |

The mixed run takes more time to sample because it drains pointer traces
in shorter batches. Use its key tail to assess the cursor workload and its
frame count to confirm that rendering continued. The socket, renderer and
GPU driver contracts allow an independent cursor path in the future.
Current VirtIO enrollment still has only the control queue.

For the first row, run the command below. Compare with
`kern.sched.input_wakeup=1` for the scoped source or `TVVT_SYNC_PRESENT=0`
for the presentation worker. Keep separate result directories. To test
software cursor motion with the worker, use `TVVT_KEY_POINTER=1`.

```sh
make -j32 benchmark-wayland-keys IOMMU_TEST_VENDOR=amd \
    TVVT_W9_LOADS=glmark TVVT_W9_TRACE=1 TVVT_KEY_SEED=271 \
    TVVT_INTERACTIVE_SAMPLES=192 TVVT_W9_TUNING=kern.sched.input_wakeup=0 \
    TVVT_SYNC_PRESENT=1 TVVT_NATIVE_RESULTS=build/p45/glmark-control
```

The scoped wake remains opt-in. The model checks flood pacing, two sources
competing for one CPU and an owner replacement invalidating a pending
preference. [Physical input wakeups](scheduler-interactive.md#physical-input-wakeups)

### Delayed two-window replay

Run `benchmark-desktop-game TVVT_GAME_DELAY=1 TVVT_INTERACTIVE_SAMPLES=128`
with `TVVT_SYNC_PRESENT=1` for the control and `TVVT_SYNC_PRESENT=0` for the
worker. The same injected 8 ms completion stall applies to the focused
60 Hz game in both cases. The runner checks that each measured key changes
the expected pixels and that a second window continues to swap.

| Presentation | IRQ-to-callback p99 | Host key-to-pixel p99 | Background swaps/s | Missed simulation ticks |
| --- | ---: | ---: | ---: | ---: |
| Synchronous | 10.31 ms | 56.00 ms | 48.81 | 0 |
| Asynchronous | 0.069 ms | 57.36 ms | 48.95 | 0 |

The worker removed the input tail from the injected stall. The changed
pixels still pass through that stall, frame pacing and the host RFB observer.
Use the IRQ-to-callback figures for input delivery and the host figures for
visible response.

### Editor replay under GPU load

`benchmark-desktop-geany GEANY_LOAD=glmark` runs Geany's existing edit,
selection, scroll and save replay while the same glmark2 workload renders
behind it. The cold-open pass runs before the background load starts. Set
`TVVT_SYNC_PRESENT=1` to repeat the synchronous control.

| Presentation | Median changed-pixel edit | Slowest of seven edits | Page-down pixels | Glmark2 frames |
| --- | ---: | ---: | ---: | ---: |
| Synchronous | 30.01 ms | 57.36 ms | 38.84 ms | 3,137 |
| Asynchronous | 29.98 ms | 30.00 ms | 39.86 ms | 3,193 |

Both runs verified the persisted edit, pointer-independent selection and
return to the first page. The small replay measures a concrete editor
workflow. The 192-key and 128-key runs supply the longer tail samples.

### Recovery checks

The native TVVT suite passed with Pixman and EGL under both virtual IOMMUs.
It exercised VT suspension and resumption, client fullscreen resize,
Waybar replacement and compositor death. A separate disposable session
terminated the GPU driver while a GLFW client continuously redrew. Both
virtual IOMMUs restored the text VT, enrolled a replacement driver, and
opened and closed a fresh native EGL session on it. The USB runtime suite
verified that a replacement signed input owner enrolls and receives mixed
PS/2 and USB traffic.

## P6 qualification

`workload show PID` reports launch identity, parent, direct member count and
CPU time. `workload run` launches an application in a fresh workload.
P6 assigns and accounts for the identities. P7 uses them to select CPU shares.
[Workload identity and boundaries](scheduler-interactive.md#workload-identity)

`benchmark-desktop-geany GEANY_LOAD=compile` checks three independent
workloads under the same live login. It also checks the saved edit and
requires build progress while the editor is open.

| Workload in the Ryzen KVM replay | Kind | Members at sample | Accounted CPU time |
| --- | --- | ---: | ---: |
| BusyBox `sleep` pipeline | Job | 2 | 1.49 ms |
| Geany editor | Application | 1 | 109 ms |
| Build shell, make and compiler workers | Application | 6 | 2.68 s |

The production process-observation suite uses a 24-member job to cross the
observation-page boundary. It checks revision invalidation, time retained
after the leader exits, and application identity through fork and exec.
The userspace suite checks concurrent logins, UID isolation, and reclamation
of the full hierarchy. The USB runtime suite checks fresh workload identities
when the signed input service is replaced. The OpenSSH fixture checks that
an authenticated remote command runs in the account's login workload.

## Timing and comparison

- Stamp IRQ entry, application callback and simulation consumption in the guest.
  Observe a uniquely identifiable changed pixel at the host. Keep guest and host
  clock domains separate unless their correlation and uncertainty are qualified.
- Exercise event-driven, 60 Hz and 120 Hz simulation. Vary input phase within
  the tick and record actual output refresh separately. Count missing responses
  and missed deadlines alongside median, p95 and p99.
- Use identical input traces and endpoints in both guests. Match mode, renderer,
  vCPU/helper placement, background load and scene; record compositor differences.
  Run VMs sequentially and alternate controls and candidates across boots.
- Run the cheapest callback and two-window regressions during development.
  Reserve full editor, GPU, game and compile replays for stage decisions. Keep
  the production demo independent of benchmark-only packages.

## P0 benchmark commands

Run the keyboard controls with the scheduler defaults. Repeat the commands
with a fresh results directory to measure boot-to-boot variation.

```sh
make -j32 benchmark-wayland-keys IOMMU_TEST_VENDOR=amd \
    TVVT_W9_LOADS='idle cpu' TVVT_W9_TRACE=1 TVVT_KEY_SEED=271 \
    TVVT_INTERACTIVE_SAMPLES=256 TVVT_NATIVE_RESULTS=build/p0/control-1-plain
make -j32 benchmark-wayland-keys IOMMU_TEST_VENDOR=amd \
    TVVT_W9_LOADS=cpu TVVT_W9_TRACE=1 TVVT_KEY_POINTER=1 TVVT_KEY_SEED=271 \
    TVVT_INTERACTIVE_SAMPLES=256 TVVT_NATIVE_RESULTS=build/p0/control-1-pointer
```

Build the reference initramfs and use the key runner for the same static
client and IRQ-entry timing. [Linux/Weston workflow](graphics-render-plan.md#linuxweston-comparison)

```sh
python3 tools/wayland_linux_latency.py "$LINUX_KERNEL" "$LINUX_INITRD" \
    build/p0/linux-cpu --keys paced --load cpu --samples 256 --seed 271
```

The existing TVVT, Wayland and PTY probes remain separate entry points.
The TVVT call below records GUI and terminal pixels under idle and CPU load.
The PTY run also exercises synthetic wakeups and verifies CPU placement.

```sh
make -j32 benchmark-tvvt-interactive IOMMU_TEST_VENDOR=amd \
    TVVT_NATIVE_RENDERER=egl TVVT_W9_LOADS='idle cpu' \
    TVVT_INTERACTIVE_SAMPLES=48 TVVT_NATIVE_RESULTS=build/p0/tvvt
make -j32 benchmark-wayland-interactive IOMMU_TEST_VENDOR=amd \
    WAYLAND_LATENCY_RESULTS=build/p0/wayland
make -j32 benchmark-interactive IOMMU_TEST_VENDOR=amd INTERACTIVE_PROFILE=0 \
    SERVICE_BENCH_VCPU_CPUS=1,2 SERVICE_BENCH_HELPER_CPUS=0,8,16,24 \
    INTERACTIVE_RESULTS=build/p0/pty
```

The game runner draws a recognizable color for each input while another
application continuously swaps a separate EGL window. Set `TVVT_GAME_HZ` to
0, 60 or 120. Zero consumes input immediately after event dispatch. The periodic
modes advance on absolute monotonic-clock deadlines and count skipped
simulation periods. Run with `TVVT_GAME_DELAY=1` to insert an 8 ms wait in the
compositor frame callback while the game has focus. This is a controlled model
of a synchronous presentation wait. The fixture records the compositor's last
frame interval at each key forward and verifies scan bytes, callback order,
simulation timestamps, changed pixels and second-window swap progress. When P5
moves completion off the event loop, move the injection point with it so the
fixture still delays presentation completion.

```sh
make -j32 benchmark-desktop-game IOMMU_TEST_VENDOR=amd TVVT_GAME_HZ=60 \
    TVVT_NATIVE_RESULTS=build/p0/game-60
make -j32 benchmark-desktop-game IOMMU_TEST_VENDOR=amd TVVT_GAME_HZ=60 \
    TVVT_GAME_DELAY=1 TVVT_NATIVE_RESULTS=build/p0/game-60-delay
```

`game-timing.json` contains paired guest IRQ, compositor, callback and
simulation measurements, plus the host-side RFB observation for each measured
press. Guest intervals use the guest monotonic clock. RFB intervals begin at
the host's injection and include the frontend update cadence. The frame
overlap is bounded by guest IRQ entry and compositor seat receipt.

## P0 baseline on Ryzen 9 9950X

The controls use the release/LTO benchmark configuration, stock CPU-local
EEVDF, two KVM vCPUs pinned to physical cores 1 and 2 in one LLC, 8 GiB of
guest RAM, and 1920×1080 VirGL output. QEMU renderer helpers use the other LLC.
The guest qualified common TSC and selected native MWAITX. The runner captures
the QEMU command, affinity snapshots, image hashes and raw timestamps under
`build/p0/`. The working tree was based on `f66af74` with unpublished W9 and
input tracing changes.

Each control row represents two boots with the same replay seed and 256
measured key presses per boot. The p99 columns show the two measurements in
boot order.

| Workload | IRQ-to-app p99 | Combined competing CPU progress |
| --- | --- | --- |
| Idle | 56 µs / 103 µs | — |
| Two CPU workers | 2.10 ms / 4.04 ms | 2.74 / 2.63 billion iterations/s |
| Two CPU workers with USB pointer motion | 7.35 ms / 6.75 ms | 2.50 / 2.51 billion iterations/s |

The ordinary CPU workload showed nearly 2 ms of p99 spread between boots,
with about 4% spread in background progress. Use repeated paired comparisons
for scheduler decisions. Keep mixed pointer traffic in the matrix because it
exercises frequent frame callbacks alongside keyboard dispatch. The table uses
the first and third pointer runs. A build briefly began during the second
pointer boot, so a fresh boot supplied the repeat.

The matched Linux 7.0.14 and Weston 14 reference measured 25 µs idle p99.
The three CPU-loaded boots measured 997, 21 and 994 µs p99, while the
competing workers sustained similar progress. This variation is visible even
with the same input seed on the first two boots. Keep the per-boot data instead
of treating a single Linux tail as a fixed target.

The two-window game runs used 48 measured inputs per mode after 64 warmup
inputs. The output stayed at 60 Hz. Values are p95.

| Simulation | IRQ to callback | Callback to simulation | IRQ wait overlapping last frame callback | Host input to pixel |
| --- | ---: | ---: | ---: | ---: |
| Event-driven | 39 µs | 0.6 µs | 0 µs | 34.29 ms |
| 60 Hz | 91 µs | 16.02 ms | 0 µs | 39.42 ms |
| 120 Hz | 43 µs | 8.07 ms | 0 µs | 37.98 ms |
| 60 Hz with 8 ms frame delay | 4.77 ms | 15.94 ms | 4.76 ms | 48.26 ms |

At 60 Hz the control and delayed run completed 49.26 and 49.28 background
swaps per second respectively. The delay appeared before the application callback
and overlapped the compositor frame, while the simulation wait stayed near
16 ms at p95. Keep the game-loop and pixel intervals alongside callback latency
when evaluating a graphics or scheduling change.

The rebuilt fixture reproduced this separation. The 60 Hz control recorded
58 µs IRQ-to-callback p95 over 128 inputs. The 48-input delay run recorded
3.75 ms, with 3.74 ms overlapping the frame callback. The host-observed pixel
p95 was 43.29 ms and 38.18 ms, respectively, across the two different sample
counts. The RFB tail varies with presentation and observation phase.

The existing RFB probes also passed. At p95 the standalone compositor took
30.62 ms over 1,000 inputs. In TVVT, the GUI probe took 28.85 ms idle and
34.62 ms with two CPU workers. The terminal probe took 31.32 ms idle and
34.88 ms under the same load. The TVVT cases used 48 measured inputs each.
These host-observed times include RFB update cadence.

The PTY benchmark completed all 15 treatments. For its three stock 5 ms
request trials at 120 Hz, PTY-to-consumer p99 was 25–86 µs idle, 1.63–4.64 ms
with two CPU competitors, and 16.64–37.02 ms with six. The scheduler output
contains the individual trials, fairness counters, synthetic paint timing and
frame skips.

## P1 fixtures and commands

The P1 trace adds queue publication and thread identity, selected and actual
dispatch CPUs, first-decision reasons, and evidence of unsafe IRQ returns.
It joins these records to the existing terminal-seat and Wayland callback
stamps. The desktop adds execution and synchronous GPU-operation boundaries
to each recorded frame. [Trace contracts](scheduler-interactive.md#input-wake-attribution)

```sh
make -j32 benchmark-wayland-keys IOMMU_TEST_VENDOR=amd \
    TVVT_W9_LOADS=cpu TVVT_W9_TRACE=1 TVVT_KEY_SEED=271 \
    TVVT_NATIVE_RESULTS=build/p1/keys-cpu
make -j32 benchmark-wayland-keys IOMMU_TEST_VENDOR=amd \
    TVVT_W9_LOADS=cpu TVVT_W9_TRACE=1 TVVT_KEY_POINTER=1 TVVT_KEY_SEED=271 \
    TVVT_NATIVE_RESULTS=build/p1/keys-pointer
```

For the overhead check, run the same TVVT pixel workload in two builds.
Set `TVVT_PROFILE_TRACE=0` for the release control and `TVVT_PROFILE_TRACE=1`
for kernel and compositor tracing. Select `TVVT_NATIVE_RENDERER=egl` and
`TVVT_W9_LOADS=cpu` in both, and keep the results in distinct directories.
Compare both host-observed pixels and competing CPU progress.

The optional `geany` package uses GTK3 and its bundled Scintilla editor.
It embeds its private editor library and uses native GTK and C++ runtime
libraries. The first port disables VTE, plugins, instance forwarding and
native language catalogs. The benchmark package supplies a fixed document,
editor settings and parallel compilation project. Both are outside the demo
package list. [Geany 2.1 release](https://github.com/geany/geany/releases/tag/2.1)

```sh
make -j32 benchmark-desktop-geany IOMMU_TEST_VENDOR=amd GEANY_LOAD=idle
make -j32 benchmark-desktop-geany IOMMU_TEST_VENDOR=amd GEANY_LOAD=compile
```

The Geany replay authenticates a regular test account on a fresh disk.
It observes the first open of a packaged read-only file, then opens an editable
copy in a fresh process. It types a fixed edit, checks the selection color,
pages down, verifies that the original viewport returns, and compares the
entire saved file with the expected content. The loaded case runs a separate
`make -j2` loop with the packaged native GCC and counts completed compile
rounds during the editable application's lifetime. Warm editing and scrolling
use a persistent RFB connection. These are host-observed results. Use the dedicated key probe for guest IRQ-to-callback
comparisons.

### Geany baseline on Ryzen 9 9950X

Both runs used the stock policy, two vCPUs on cores 1 and 2, and the same
Geany build and document. The replay verified the selection, return to the
initial viewport, and the full saved file.

| Load | First open observed | Median of seven warm edits | Page Down observed | Complete compiler rounds during editing |
| --- | ---: | ---: | ---: | ---: |
| Idle | 707 ms | 30.02 ms | 38.6 ms | 0 |
| Two native GCC jobs | 1,049 ms | 29.99 ms | 67.8 ms | 1 |

The warm-edit values are near the frontend's observation cadence. They
establish a replay baseline and cannot resolve sub-millisecond scheduling
effects. Raw observations live under `build/p1/geany-*`.

### Trace overhead

Two CPU competitors ran during each 64-sample pixel case. The profiled build
enabled kernel input capture and the compositor's key and frame clocks.

| Case | Trace off p95 | Trace on p95 | Competing work off / on |
| --- | ---: | ---: | ---: |
| TVVT GUI | 34.72 ms | 34.81 ms | 2.61 / 2.63 billion iterations/s |
| TVVT terminal | 37.15 ms | 34.88 ms | 2.57 / 2.59 billion iterations/s |

This pair shows no clear cost at the RFB observer's resolution. The baseline
already exhibits boot-to-boot variation, so these runs do not bound
sub-millisecond trace overhead.

### Slow-key attribution

The stock scheduler traces joined every measured press. The input worker's
queue placement joined on all 256 keyboard-only presses and 244 of 256
presses with concurrent pointer motion. Neither run observed a placement-to-
dispatch migration or an unsafe return for the joined wakes.

| Interval summed across presses above 1 ms | CPU competition | CPU and pointer motion |
| --- | ---: | ---: |
| Slow presses | 6 | 91 |
| Seat send to compositor receive | 16.23 ms | 304.87 ms |
| Overlap with the last compositor frame | 16.19 ms | 302.74 ms |
| Overlap with GPU snapshot export | 4.17 ms | 84.38 ms |
| Overlap with synchronous GPU presentation | 11.97 ms | 218.00 ms |
| Compositor runnable overlap | 0.09 ms | 10.42 ms |
| Input worker runnable overlap | 0.07 ms | 33.17 ms |

The intervals can overlap. Snapshot export and output presentation account
for almost all the observed seat delay in these runs. The mixed case also
recorded 26 first decisions deferred by dispatch protection, 15 by virtual
deadline and two by fair eligibility. The per-key records and summary
are under `build/p1/keys-*`.

The controlled two-window delay also remained distinguishable. Its slowest
key took 6.84 ms from IRQ to callback. It overlapped 6.81 ms of a 10.05 ms
frame callback that used 0.065 ms of compositor thread CPU time. That key
arrived after snapshot export and presentation, during the injected sleep.

For a CPU-contention control, the same keyboard-only workload ran with
`TVVT_W9_TUNING='kern.sched.protect_ns=3000000'` and 128 samples. It recorded
29 first decisions held by dispatch protection. Input placement to dispatch
reached 2.23 ms at p95. Across the 102 presses over 1 ms, 188.42 ms of the
191.54 ms seat interval overlapped compositor runnable time, while 3.91 ms
overlapped a frame callback. This deliberate test setting reproduced a
scheduler delay on the same input path.

## P7 qualification

`test-fair-hierarchy` drives the real hierarchical policy and ledger with a
deterministic clock. It checks same-user application siblings and separate UID
branches, including 32 competing workers, least-worker progress, dormant
branches, migration, reassignment and reclamation. The shares are CPU-local.
[Workload scheduling contract](scheduler-interactive.md#cpu-local-workload-fairness)

`benchmark-workload-fairness` compares two real application workloads on
one guest CPU with an independently pinned two-vCPU KVM guest. Its zero-worker
run measures uncontended progress. `benchmark-desktop-geany` accepts
`GEANY_LOAD=compile-1`, `compile-8` and `compile-32` to edit the same project
under the same 32-object build. Run each profile with and without
`SCHED_WORKLOAD_GROUPS=1`, keeping the port packages, VM topology, renderer
and hardware wait backend constant.

### CPU shares on Ryzen 9950X KVM

Two vCPUs used host CPUs 1 and 2. The workers competed on one guest CPU
for one second. Both images used full LTO and hardware MWAITX.

| Build workers | Editor share, flat | Editor share, grouped | Least-served build worker, grouped |
| --- | ---: | ---: | ---: |
| 1 | 50.09% | 49.96% | 499.05 ms |
| 8 | 11.01% | 50.12% | 59.76 ms |
| 32 | 3.00% | 50.01% | 14.44 ms |

The build workload received about half the CPU in each grouped run.
Across two further same-LLC runs and a split-LLC run on host CPUs 1 and 9,
the grouped editor's 32-worker share stayed between 49.96% and 50.02%.
The migration model separately checks moving an admitted thread between
two live CPU ledgers. The independent live UID fixture with 32 workers
measured 3.00% flat and 50.12% grouped. Its least-served grouped build
worker received 13.60 ms.

The uncontended thread received 998–999 ms of CPU time in each one-second
window. Solo loop throughput varied between boots. Same-LLC paired
grouped results ranged from 9% lower to 14% higher than flat; the
split-LLC pair differed by less than 0.2%.

### Geany during a fixed 32-object build

The same-LLC tests verified host affinity before and after each replay.
Both policies saved the expected text and the build completed all 32
objects. The table describes seven visible edits per boot. Frame pacing
and RFB sampling contribute to these times.

| Make jobs | Flat median / slowest edit | Grouped median / slowest edit | Build rounds during edit, flat / grouped |
| --- | ---: | ---: | ---: |
| 1 | 30.0 / 59.0 ms | 30.0 / 30.1 ms | 1 / 1 |
| 8 | 59.8 / 149.5 ms | 30.0 / 59.3 ms | 2 / 1 |
| 32 | 30.0 / 929.2 ms | 30.0 / 59.5 ms | 3 / 1 |

The grouped 32-job run improved the slowest edit. Fewer background
rounds finished during that replay, which also had a shorter editing
window. Use the fixed-duration CPU test to compare sustained shares.

## P8 dependency qualification

A scheduler handoff needs a blocked caller, an exact runnable worker and a
request lifetime that revokes the remaining allowance on reply, cancellation
and peer loss. The measurement must distinguish the worker waiting for CPU time from
a blocked worker, an unclaimed request, and a synchronous API waiting for the
device. The existing desktop key profile now summarizes those overlapping
intervals and their observation coverage per run.

| Path | What the trace can establish |
| --- | --- |
| Physical USB/PS/2 input and desktop seat | The traced driver, input service and compositor can be runnable while a report or packet is pending. They are asynchronous producers/consumers and have no blocked calling app to lend time. |
| Compositor export/present | Frame timing reveals overlap with a synchronous call. That interval alone cannot identify runnable provider work. A GPU fence can still be outstanding. The production presentation path also retires displayed frames asynchronously. |
| Direct terminal and Internet socket I/O | An enrolled peer publishes requests and completion predicates in shared memory. Poll/wait activity does not bind one outstanding call to an exact runnable thread. Adding kernel bookkeeping to each request would change the steady-state fast path. |
| Copied stream fixture | The provider is known at publication and a worker can be observed after it claims the request. A pre-claim wait does not identify that worker. The fixture is separate from desktop production traffic. |
| Reference service chain | The warmed runs join admission, claim and worker wake. They show delay among equal-weight peers. [Dependency timing](service-dependencies.md#scheduler-wake-attribution) |

The 256-key CPU-plus-pointer production replay joined all samples with
hardware MWAITX enabled. The p50/p95/p99 IRQ-to-callback times were
0.122/1.582/4.623 ms. Nine keys overlapped more than 1 ms of runnable
`input-srv` time (maximum 4.65 ms). The compositor's maximum attributed
runnable time was 0.423 ms. None of these asynchronous events had a
blocked requester. The run captured no complete synchronous export or
presentation spans, so it supplies no worker attribution for those calls.

The 192-key synchronous glmark2 control captured complete export and
present spans. Of the 16 keys above 1 ms, about 20.7 ms of aggregate
pending-seat time overlapped synchronous presentation, compared with
0.23 ms attributed to the compositor being runnable. Present overlap
peaked at 1.52 ms. That overlap locates the operation; it does not
identify a runnable driver thread on which the compositor was blocked.

The warmed six-competitor reference chain recorded 320 worker claims,
105.0 ms of aggregate claim-queue residence and 72.2 ms overlapping the
recorded worker wake intervals. No request arrived with both workers
already busy. Equal-weight peers competed for the CPUs. The reference chain did
not reproduce a priority inversion.

Keep dependency handoff disabled until a production trace identifies a
bounded, request-scoped priority inversion. The P4 physical input preference
remains a separate source-scoped policy.

## P9 default qualification

Run the policy comparisons sequentially. Use the same userspace packages,
1080p VirGL mode, 8 GiB guest memory, seeded input sequence and host helper
mask within each placement. Start each policy in a new VM with a disposable
copy of the assembled root. Record the filesystem format with the results. Keep guest workers scheduler-managed.

| Ryzen 9950X placement | Host vCPU pins | Guest topology |
| --- | --- | --- |
| Same LLC | 1, 2 | Two cores sharing one LLC |
| Split LLC | 1, 9 | Two separate LLC domains |
| SMT | 1, 17 | Two siblings on one physical core |

Record press and release distributions, counts above 1 ms and 4 ms, and
total and least-worker progress. Use IRQ entry to Wayland callback for the
Linux comparison. Use RFB changed pixels for the Geany replay and report
Doom's simulation and pixel timings separately. Favor policies whose tails
improve across placements and whose competing work continues to progress.
Use sustained shares and worker progress alongside the key latency tails.

The matrix consumes prebuilt images. Assemble both EEVDF variants with
`tvvt-native-images`, `TVVT_NATIVE_RENDERER=egl`,
`TVVT_NATIVE_PANEL=quickshell`, `TVVT_NATIVE_LATENCY=1`,
`TVVT_KEY_PATTERN=paced`, `TVVT_NATIVE_LOGIN=demo`,
`TVVT_NATIVE_ROOT_SIZE_MB=2048`, `LTO_DEFAULT=1` and
`TVVT_NATIVE_EXTRA_PORTS='geany-benchmark chocolate-doom glmark2'`.
Keep each `root.img`, `images/tvvt-native.img` and `kernel/tunix.elf`
together in a separate directory. The two build variants differ in
`SCHED_WORKLOAD_GROUPS`. Run from the checkout:

```sh
python3 tools/desktop_policy_matrix.py build/p9/screen \
    --flat build/p9/image-0 --grouped build/p9/image-1 \
    --placement same:1,2 smt:1,17 \
    --policy stock grouped short reuse scoped 1ms short-reuse --trace

cc -O2 -shared -fPIC tools/mesa_affinity_guard.c -ldl -o build/p9/mesa-affinity-guard.so
python3 tools/desktop_policy_matrix.py build/p9/split-screen \
    --placement split:1,9 --policy stock grouped short reuse scoped 1ms short-reuse \
    --trace --mesa-affinity-guard build/p9/mesa-affinity-guard.so
```

A split placement has no entire spare LLC on the 9950X. The optional host
test library rejects Mesa's subsequent affinity writes in the benchmark QEMU
process. The affinity probes still check every helper against the requested
mask. Use the same library for the paired Linux reference and Tunix runs.

Each run retains per-edge samples, the guest command, verified affinity,
work counters and workload-specific validation. Use `--linux KERNEL INITRD`
with keyboard-only `idle cpu io gpu` cases. The reference runner uses
the same two-vCPU topology, PS/2 scan set and key sequence.

### Editor progress under compilation

Each boot ran the same seven visible edits while Make rebuilt 32 objects.
The host verified affinity at the start and end of the replay. All runs
saved the expected text.

| Placement | Flat median / slowest edit | Grouped median / slowest edit | Build rounds during edit, flat / grouped |
| --- | ---: | ---: | ---: |
| Same LLC | 30.0 / 837.4 ms | 30.0 / 59.1 ms | 3 / 1 |
| Split LLC | 89.3 / 749.3 ms | 30.0 / 89.3 ms | 3 / 1 |
| SMT | 89.8 / 809.4 ms | 30.0 / 59.7 ms | 3 / 1 |

Foreground and build work continued under both policies. The longer flat
replays gave the build more time to complete rounds. The fixed-duration
P7 share test isolates the CPU allocation effect.

### IRQ-to-callback under CPU competition

Each case used 192 measured presses and two scheduler-managed CPU workers.
Times in the table are p50 / p95 / p99. The workers' total rate is
shown in billions of iterations per second.

| Placement | Flat EEVDF | Grouped EEVDF | Over 1 ms, flat / grouped | Worker rate, flat / grouped |
| --- | ---: | ---: | ---: | ---: |
| Same LLC | 0.111 / 0.178 / 2.185 ms | 0.104 / 0.119 / 1.316 ms | 2 / 2 | 2.73 / 2.70 |
| Split LLC | 0.110 / 0.121 / 1.964 ms | 0.120 / 0.186 / 0.256 ms | 2 / 1 | 2.67 / 2.67 |
| SMT | 0.073 / 0.137 / 1.405 ms | 0.111 / 0.124 / 0.173 ms | 4 / 1 | 2.68 / 2.69 |

The GPU case gave mixed p95 results. Grouping improved p99 on split LLC
and SMT, and raised it from 1.87 ms to 2.01 ms on same LLC.
The two split-LLC idle misses in the grouped screening boot also warrant
checking against the loaded results before attributing idle tail changes.

### Linux reference at the same input boundary

The reference booted the pinned Linux 7.0.0-48 image and Weston 14.0.2 DRM kiosk.
Both guests used PS/2 scan set 2 and started timing at IRQ handler entry.
The samples end at the Wayland application callback, before applying the
key to the scene. Each placement used the same 192 measured presses and
two CPU competitors.

| Placement | Linux p95 / p99 | Grouped Tunix p95 / p99 | Linux presses over 1 ms | Tunix presses over 1 ms |
| --- | ---: | ---: | ---: | ---: |
| Same LLC | 18 / 24 µs | 119 / 1,316 µs | 0 | 2 |
| Split LLC | 26 / 550 µs | 186 / 256 µs | 1 | 1 |
| SMT | 21 / 30 µs | 124 / 173 µs | 0 | 1 |

Linux had the lower p95 in every placement. Single-boot p99 values are
sensitive to a few outliers, including the split-LLC Linux run. With no
CPU competitors, Linux p95 was 19–20 µs and grouped Tunix p95 was
52–61 µs. Linux redraw and I/O control runs are in the raw matrix.
Use the keyboard-only CPU cases for the direct comparison above.

### Presentation and scheduler controls

With flat EEVDF held fixed, asynchronous presentation gave lower p99
than synchronous presentation under the same glmark2 workload. Frame
counts cover the foreground measurement interval.

| Placement | Async / sync key p99 | Async / sync frames |
| --- | ---: | ---: |
| Same LLC | 1.87 / 2.50 ms | 9,121 / 9,053 |
| Split LLC | 2.22 / 2.39 ms | 8,784 / 8,713 |
| SMT | 1.96 / 2.12 ms | 8,887 / 8,911 |

The separate scheduling controls used flat EEVDF to isolate each change.
The table gives CPU-load key p99 in ms. Each entry represents one boot.

| Setting | Same LLC | Split LLC | SMT |
| --- | ---: | ---: | ---: |
| Stock 5 ms request | 2.185 | 1.964 | 1.405 |
| 1 ms request | 1.465 | 1.053 | 0.707 |
| Short-burst renewal | 1.358 | 0.127 | 1.222 |
| 50 µs timer reuse | 1.317 | 2.712 | 3.582 |
| Short bursts and timer reuse | 1.358 | 1.129 | 0.749 |
| Scoped physical input wake | 0.179 | 1.334 | 0.136 |

The 1 ms request helped the flat CPU test, while the same-LLC GPU p99
increased from 1.87 to 2.27 ms and worker rate in the CPU case fell about 4%.
The combined short-burst and timer profile lost about 5–6% CPU worker
throughput across the three placements. Grouping improved the editor
replay and the CPU-load tail with a smaller throughput change.

On the grouped kernel, the scoped preference was tested again with two
CPU competitors and concurrent USB pointer motion. The 256-press profiles
showed mixed tails and almost identical worker throughput.

| Placement | Grouped p95 / p99 | Grouped + scoped p95 / p99 | Over 1 ms, grouped / scoped |
| --- | ---: | ---: | ---: |
| Same LLC | 1.23 / 3.19 ms | 1.50 / 3.20 ms | 39 / 45 |
| Split LLC | 2.32 / 4.20 ms | 1.38 / 2.68 ms | 63 / 55 |
| SMT | 1.80 / 3.99 ms | 1.52 / 3.13 ms | 57 / 55 |

Scoped wakes can reorder eligible peers within the selected workload.
They do not give that workload precedence over a sibling group.

### Short-burst renewals with grouping

The same mixed-input test saw a consistent gain from short renewals
with grouping enabled. CPU worker throughput stayed within 0.5% of
the grouped control in each pair.

| Placement | Grouped p95 / p99 | Grouped + short renewals p95 / p99 | Over 1 ms, grouped / short |
| --- | ---: | ---: | ---: |
| Same LLC | 1.23 / 3.19 ms | 1.18 / 1.69 ms | 39 / 38 |
| Split LLC | 2.32 / 4.20 ms | 1.21 / 1.51 ms | 63 / 45 |
| SMT | 1.80 / 3.99 ms | 1.18 / 1.42 ms | 57 / 35 |

The glmark2 cross-check exercised the combined default during rendering.

| Placement | Grouped / grouped + short p99 | Grouped / grouped + short frames |
| --- | ---: | ---: |
| Same LLC | 2.01 / 0.71 ms | 9,251 / 8,884 |
| Split LLC | 2.09 / 1.88 ms | 8,797 / 8,647 |
| SMT | 1.75 / 1.99 ms | 8,762 / 8,790 |

Graphics progress remained close across the pairs. Short renewals gave
the strongest gain in mixed keyboard and pointer traffic. The GPU-only
key profile had a small p99 increase on SMT.

### Doom simulation and presentation

Each timedemo completed 7,117 tics. The separate live replay verified
24 turns and measured wall time from host input to changed pixels.
Both competing workers progressed throughout each mode.

| Placement | Flat / grouped timedemo | Flat / grouped visible p95 |
| --- | ---: | ---: |
| Same LLC | 199.9 / 204.7 fps | 61.21 / 61.37 ms |
| Split LLC | 202.4 / 202.0 fps | 61.69 / 61.73 ms |
| SMT | 211.8 / 187.0 fps | 61.28 / 61.50 ms |
| SMT, reversed order | 196.9 / 186.6 fps | 61.37 / 61.53 ms |

The SMT pairs showed a throughput tradeoff while sharing a single
physical core. The foreground Geany tail improved on that placement,
and the live game kept the same visible response. These workloads favor
grouping for desktop use while retaining the flat control for throughput
experiments.

The combined policy with short renewals reached 216.0 fps on SMT
with 61.46 ms visible p95 in
its qualification boot. The single combined-policy run recovered the
earlier throughput gap. Keep the repeated grouping-only result in the
comparison rather than treating this one result as a throughput guarantee.

### Selected defaults

| Control | Default | Basis |
| --- | --- | --- |
| Workload hierarchy | Enabled for CPU-local EEVDF | Protects the editor under parallel compilation and improves the CPU-load input tail across all three placements. |
| Automatic short-burst renewal | Enabled with the hierarchy | Reduces the mixed keyboard and pointer tail while preserving worker progress. The 1 ms bound applies after qualified blocking. |
| Base fair request | 5 ms | Retains the full request for CPU-bound work and explicit batch hints. |
| Dispatch protection | 50 µs | Keeps the existing dispatch protection during these comparisons. |
| Remote-wake timer reuse | Off | The SMT tail and combined worker rates favor immediate notification. |
| Scoped physical input preference | Off | The grouped trials vary by placement. The scoped mechanism remains available for targeted tests. |
| Asynchronous TVVT presentation | Enabled | Sustains GPU frame progress and reduces time spent waiting for presentation in the input loop. |
| Dependency handoff | Disabled | The P8 evidence lacks a production request with an exact runnable worker and blocked caller. |

`SCHED_WORKLOAD_GROUPS=0` selects flat accounting and the earlier
automatic-renewal default. The scalar controls remain available through
[runtime tuning](runtime-tuning.md).

The hardware qualification covers KVM on the Ryzen 9950X with native
MWAITX. The N100's documented Linux endpoints were unreachable during
P9. Keep WAITPKG hardware measurements separate from these trials.

The default build passed the scheduler models, the four-vCPU userspace
suite, live cross-UID shares, and the required-MWAITX, AUTO and masked
service profiles. The copied-service pressure fixture now validates the
documented peer teardown at the byte-capacity boundary while preserving
its independent cancellation and accounting checks.
[Service pressure contract](service-execution.md#copied-runtime-and-coverage)

The qualification artifacts are indexed by `build/p9/report.json`.
It points to per-boot results and excludes runs rejected by the
affinity or startup checks.
