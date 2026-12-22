# Application benchmarks {#app_benchmarks}

Run `make -j32 benchmark-apps` on the Ryzen 9950X. The target stages cached
tpkgs in `build/app-bench` and boots a disposable 8 GiB KVM guest with
production LTO and two vCPUs by default. Before measuring, it requires a
qualified common TSC and a successful userspace probe of the selected
`QEMU_WAIT` backend. It records QEMU affinity before and after measurement.
The defaults place the vCPUs on
separate physical cores in one LLC. Use `USERLAND_BENCH_VCPUS` and
`USERLAND_BENCH_HELPERS` to match another host or to compare split LLCs and
SMT siblings. `APP_BENCH_SAMPLES` defaults to three. The guest serial,
command line and affinity reports are under `build/app-bench/app-bench-vm/results`.
Redirect Make's output to retain the per-sample data and summary. Set
`APP_BENCH_PORTS='7zip stockfish'` to run only the C++ workloads.

| Package | Workload and reported metric |
| --- | --- |
| `openssl` | Three-second EVP runs on 16 KiB buffers for AES-128-GCM, ChaCha20-Poly1305 and SHA-256, reported in bytes/s using elapsed time. The two-worker case uses OpenSSL's `-multi` processes. |
| `c-ray` | Upstream C-Ray 1.1 pthread renderer with the packaged scene, 3840×2160 and one ray per pixel. The timer measures rendering in milliseconds. A smaller render is verified against a reference digest with both worker counts. |
| `7zip` | The GCC C/C++ build of `7zz` 26.06 with no optional assembly or RAR support. Built-in LZMA compression and decompression at a fixed 4 MiB dictionary, reported separately in KiB/s. The smoke test creates, tests and extracts an archive. |
| `stockfish` | Stockfish 19 with AVX2 and the release's embedded, checksum-pinned NNUE weights. A fixed-depth search checks the node count. `speedtest` uses a 128 MiB hash and a six-second target, reporting nodes/s. |
| `coremark` | EEMBC CoreMark v1.01, upstream 2 KiB performance profile with automatic iteration calibration. The portable timer uses `CLOCK_MONOTONIC`. Upstream emits a score in iterations/s after validating the CRCs and minimum run time. |

Both C-Ray and CoreMark preserve their upstream workloads. C-Ray's one-ray
setting avoids libc-dependent jitter and measured runs discard the image.
CoreMark's upstream build-time context count is 32 for this package. The
runner passes `M1` and `M2` explicitly. Both workloads use native pthreads.
OpenSSL uses the same package as the normal Tunix userland.

`make -j32 port-build PORT=c-ray` and `PORT=coremark` produce individual
packages. `port-test` uses the same guest runner for the selected port.
A [tpkg lock](tpkg.md) can record the exact benchmark packages and export
the verified prebuilt payloads for offline staging. Install the packages
individually to run them on a persistent Tunix system. The 7-Zip and Stockfish
ports reuse the Tunix cross compiler and packaged C++ runtime. A source build
needs the toolchain products from `make gnu-seed`; a prebuilt needs only its
runtime dependencies.

## Interbench

The opt-in `interbench` tpkg packages Con Kolivas's v0.31 benchmark. It
measures the latency and jitter of synthetic desktop-style workloads and the
fraction of deadlines met under load. The Tunix runner checks video with
and without CPU contention, X-style work under contention, and a real-time
audio workload. Each case runs for 10 seconds and uses two CPU burners
where applicable in this example.

```sh
make -j32 benchmark-apps IOMMU_TEST_VENDOR=amd \
    APP_BENCH_PORTS=interbench APP_BENCH_WORKERS=2
```

The runner requires access to `SCHED_FIFO` for the timing helper and rejects
results if it is unavailable. Ordinary video and X-style work still run
under the fair scheduler. Interbench reports mean, standard deviation and
maximum latency in milliseconds for those cases and microseconds for the
real-time case. It prints desired CPU time and deadlines met as percentages.

When running manually, use a scratch directory. Calibration is saved there
as `interbench.x86_loops_per_ms`. Run with `-b` to recalibrate in a reused
scratch directory after changing the CPU placement or build.
The default load set includes disk workloads that create files as large as
guest RAM. Use `-w` to select a CPU-only load, for example
`interbench -c -t 10 -L 2 -W Video -w Burn`. Tunix skips `Memload` because it
requires separate disk swap capacity. Nonzero `-B` and `-N` nice values
are unsupported by the native port.

Use this same patch series for cross-OS comparisons. It uses monotonic elapsed
time, calibrates from the median of warmed loop samples, and corrects the
latency variance calculation. Calibration, simulated work and CPU burners
call the same x86 burn routine so compiler unrolling cannot change the
calibrated work. The X workload uses simulated CPU bursts and measures
scheduler behavior without running a graphics server.
Use the [terminal and paint benchmark](scheduler-interactive.md) alongside
interbench when comparing changes to input dispatch and interactive policy.

## Comparing with Linux

Build the same archives with the same compiler generation, optimization and
ISA baseline. Apply the same monotonic timer patches. Build C-Ray with
`-O3 -ffast-math -ffp-contract=off` and CoreMark with `PORT_DIR=linux64`,
`-O2 -DMULTITHREAD=32 -DUSE_PTHREAD=1`, and pthreads. Use the same OpenSSL
version and record the provider and assembly choices. Build 7-Zip in
`CPP/7zip/Bundles/Alone2` with `make -f makefile.gcc DISABLE_RAR=1
MY_ARCH_2=-march=x86-64-v3`. Build Stockfish in `src` with the verified net
available locally and `make ARCH=x86-64-avx2 COMP=gcc all`. Put the Linux
executables in one directory and point the runner at that directory and the
pinned C-Ray scene in the command below.

```sh
python3 tools/app_benchmark.py --native-bin /path/to/bin \
    --scene build/app-bench/ports-root/usr/share/c-ray/scene \
    --vcpu-pins 1,2 --samples 3
```

Run the guest and native measurements sequentially with the host otherwise
idle. Perform a matched Linux KVM run before attributing a native-to-guest
gap to Tunix. Compare the sample ranges and individual algorithms. The
single-worker cases mainly measure the compiled workload and CPU path. The
two-worker cases also measure scheduling, contention and topology. Keep
these comparisons separate from storage and IPC benchmarks.

### Scaling across two LLCs and SMT

Set `APP_BENCH_SMT_VCPUS=28` and select worker counts with
`APP_BENCH_WORKERS`. The placement helper assigns consecutive guest SMT
pairs to host siblings and validates the complete QEMU thread affinity.

```sh
make -j32 benchmark-apps IOMMU_TEST_VENDOR=amd \
    APP_BENCH_PORTS='7zip stockfish' APP_BENCH_SMT_VCPUS=28 \
    APP_BENCH_WORKERS=1,2,4,7,8,12,14,16,20,24
```

On the Ryzen 9950X, guest vCPUs 0–13 use host CPUs 1–7 and 17–23, and
guest vCPUs 14–27 use host CPUs 9–15 and 25–31. QEMU helpers can run on
CPUs 0, 8, 16 and 24. Both guest LLCs have seven cores, each
with two SMT threads. The guest reports QEMU's 16 MiB L3 geometry and
the physical host has 32 MiB per LLC. Application threads use normal
scheduler placement.

Use the same worker counts and `--smt-vcpus 28` in the native runner.
It uses the same 28 logical CPUs as the process's allowed set.

```sh
python3 tools/app_benchmark.py --native-bin /path/to/bin \
    --package 7zip --package stockfish --smt-vcpus 28 \
    --workers 1,2,4,7,8,12,14,16,20,24 --samples 3
```
