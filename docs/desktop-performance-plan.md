# Measuring desktop responsiveness

Use the [scheduling policy](scheduler-interactive.md) to choose the control to vary.
Measure input delivery separately from rendering and presentation. A faster
callback can still miss the next frame. Check background progress alongside
foreground latency.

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

## Keyboard, editor and game workloads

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
client and IRQ-entry timing. See [keyboard timing](graphics-render-plan.md#wayland-key-latency).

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

## Attributing delays

The input trace adds queue publication and thread identity, selected and actual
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
