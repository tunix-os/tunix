# Firefox ESR {#firefox_esr}

Tunix Browser is an unofficial native port of Firefox Extended Support
Release. Use **Super+Space** in TVVT and type **Firefox**, or run
`firefox https://example.org/` as a regular user. The package also provides
`firefox-esr`. Both launch the same browser.

TVVT draws the window controls by default. The package registers a desktop
entry for HTML, PDF and web links. To choose Firefox as the handler for links
when another browser is installed, run
`xdg-mime default firefox-esr.desktop x-scheme-handler/http x-scheme-handler/https`.

## Install or build

| Goal | Command on the development host |
| --- | --- |
| Prepare the target Rust compiler once | Follow [Rust setup](rust.md), then `make -j32 rust-cross`. |
| Populate the binary package cache | `make -j32 firefox` |
| Start a fresh desktop and create a regular account | `make -j32 demo FIREFOX=1 DEMO_LOGIN_POLICY=graphical` |
| Start an accelerated desktop with account setup | `make -j32 demo FIREFOX=1 QEMU_VIRGL=1 DEMO_LOGIN_POLICY=graphical` |
| Require saved binaries for the entire image | `make -j32 demo FIREFOX=1 TPKG_BINARY_ONLY=1` |

For the accelerated desktop, first [build QEMU with the matching renderer](graphics-render-plan.md#virgl-qualification).
Run `firefox` as the regular account and open `about:support` to check
the compositor and both WebGL renderers.

**Demo recreates the disk on every launch.** Use a persistent root to keep
bookmarks, passwords and add-ons. You can combine the demo options above.
Without `DEMO_LOGIN_POLICY=graphical`, demo starts with the usual root
login. [Create a regular user](multi-user.md#add-a-desktop-administrator)
and log into that account before browsing.

The ordinary browser creates its own profile
under the user's configuration directory. A fresh account normally uses
`~/.config/mozilla/firefox/`. Existing profiles can retain older preferences.

The [ports workflow](ports.md) installs the browser and its dependencies
through `firefox-esr`. Its private Gecko, NSPR and NSS libraries live in
`/usr/lib/firefox-esr/`. Use the matching `certutil` there for profile
administration. The separate `firefox-esr-tests` package adds the JS shell
and matching test headers. The desktop needs only the main package. Its
dependencies include proportional and monospace DejaVu, GNU Unifont for
script fallback and Noto Color Emoji.

A source build uses the [Tunix Clang 23 cross driver](native-toolchain.md#clang-and-llvm),
LLD, the GNU target runtime, the Linux-hosted Tunix Rust slot and Mozilla's
vendored crates. Have GCC, G++, Python, Perl, GNU Make,
pkg-config, Autoconf 2.13, NASM, LLVM/Clang 22 with libclang, bindgen and
cbindgen on the host. Known working tool versions include NASM 3.01,
bindgen 0.72.1 and cbindgen 0.29.4. Set `RUST_CROSS_DIR` for a nonstandard
compiler workspace.

### Compiler and control-flow checks

| Configuration | C/C++ policy |
| --- | --- |
| Production SDK (default) | Clang ThinLTO and trapping virtual-call CFI on hidden Gecko C++ code. The package build checks the actual DOM bitcode and the linked engine. |
| `PORTS_FEATURES=firefox-esr.cfi=off` | Keep Clang and ThinLTO, omit the virtual-call checks. |
| `PORTS_FEATURES=firefox-esr.clang=off` | Select the GNU cross compiler and full GCC LTO for a production SDK. |
| SDK with LTO disabled | No CFI. Explicitly requesting CFI with an incompatible compiler or SDK is an error. |

The compiler must see every implementation of a checked interface in its
link unit. Bootstrap and formatting interfaces cross shared-library
boundaries. XPIDL interfaces can have JavaScript and Rust implementations.
The patch marks these interfaces with [public LTO visibility](https://clang.llvm.org/docs/LTOVisibility.html).
It preserves the runtime's symbol visibility. This is scoped virtual-call
checking, without kernel KCFI or cross-DSO enforcement.

Rust keeps its own LLVM version. Native objects used by Rust archives stay
in machine-code form. The compiler choice leaves CET, worker confinement and
the JIT publication rules intact. A CFI trap is an error. It must never
silently change execution tiers.

### Trial builds with compiler feedback

The optional GCC training workload runs two local page layouts and SpiderMonkey exercises
inside Tunix. Browser workers keep their normal filesystem and exit policies.
Neither the workload nor the compiler counters are installed in the browser.

```sh
export PORTS_FEATURES=firefox-esr.clang=off
make -j32 port-train PORT=firefox-esr
make -j32 port-sample PORT=firefox-esr
make -j32 test-firefox TPKG_PGO=firefox-esr TPKG_BINARY_ONLY=1
make -j32 benchmark-firefox TPKG_PGO=firefox-esr TPKG_BINARY_ONLY=1
make -j32 benchmark-firefox TPKG_PGO=0 TPKG_BINARY_ONLY=1
unset PORTS_FEATURES
```

Stage both variants before timing. A binary-only run also requires the
development packages for the browser fixtures. See [training and
promotion](build-lto.md#training-a-package) for how to select a trial across
workspaces. The Firefox user profile containing preferences and bookmarks
is independent of this compiler data.

### Host tools for source builds

`make firefox` and `make demo FIREFOX=1` use the same host tools. Only the
Firefox recipe searches `$FIREFOX_HOST/bin` and `$FIREFOX_HOST/usr/bin`
before the system `PATH`. The default is `build/firefox/host` in the outer
workspace. These local files are outside Git. To keep them across build
cleanups, set `FIREFOX_HOST` to a persistent directory.

For example, to use a local Autoconf 2.13 package on a Debian-based host,
extract its complete tree so that the matching macros accompany the script.

```sh
dpkg-deb -x /path/to/autoconf2.13.deb build/firefox/host
make -j32 ports-plan FIREFOX=1
```

A compatible binary hit needs neither cross Rust nor Mozilla's build tools.
Changes to consumed development headers can require a fresh Firefox build.
Source builds also fetch the pinned x86-64 Linux
[WASI SDK](https://github.com/WebAssembly/wasi-sdk/releases/tag/wasi-sdk-30)
for the isolated libraries. The `firefox` target checks the assembled package
on both source and binary builds. This includes the interpreter, CET notes,
segment permissions, worker catalog and pinned add-on.

## Defaults and updates

| Area | Behavior |
| --- | --- |
| Search and startup | DuckDuckGo for normal and private search, blank home and new tabs, search suggestions and sponsored surfaces off. |
| Tracking | Tracking protection and Global Privacy Control on. Full [uBlock Origin](https://addons.mozilla.org/firefox/addon/ublock-origin/) ships as the signed Manifest V2 distribution extension. Firefox installs it per profile. Manage it from Add-ons. A fresh profile can take time to initialize the filter lists. |
| Networking | Native DNS by default. Speculative connections, predictor, DNS prefetch, captive portal and connectivity probes are off. |
| Reporting | Telemetry uploads, experiments, marketing attribution and automatic crash submission are off. |
| Security | Keep certificate validation, Safe Browsing, Remote Settings and signed extension updates. |
| Upgrades | Update the entire package with [tpkg](tpkg.md). The Mozilla application updater is disabled. Keep the OS libraries and browser revision current. |

Firefox defaults to the [system resolver](network-dns.md#encrypted-dns-and-local-validation)
(`network.trr.mode=5`). Its system DNS requests follow the selected network
context, split DNS rules, DNS over HTTPS and local DNSSEC policy. To use
Firefox's own resolver, select a provider in Privacy & Security under DNS
over HTTPS. This is a separate browser policy. In particular, a private
browser query bypasses system split DNS routing and local validation.

Before the first navigation, Firefox can contact Mozilla for settings, push
notifications and add-on checks. uBlock Origin can also contact third-party
filter-list providers. Inspect `about:policies`, `about:support` and
`about:addons` for the effective policy, engine capabilities and extensions.

## Inspect a running browser

`about:processes` shows CPU time and resident memory for the browser and
its live workers. Firefox queries the [native process API](process-observation.md)
on a background thread. It needs no `/proc` mount. CPU time includes user
and kernel execution. RSS includes shared mappings, so adding rows can
overstate physical RAM consumption. Per-thread breakdowns, private physical
bytes and GPU execution time are unavailable.

## Worker authority

The browser process owns the GTK window, Wayland connection and profile.
It launches Gecko workers with [private native views](confinement.md#native-workers-with-a-private-runtime)
and `tunix_worker_spawn_limited`. The launcher passes only required descriptor
slots, a small environment, library sources and selected read-only runtime
directories. Each worker gets private scratch space and an isolation domain
before its first instruction. An unknown process type or failed admission
fails the launch.

| Role | Additional authority |
| --- | --- |
| Content | May retain the parent's JIT eligibility. No independent network context. A local document can receive a read-only file handle selected by the parent. No general access to neighboring files. |
| Socket | Retains the inherited [network context](network-runtime.md) for sockets and DNS. No JIT. |
| Media and utility | No JIT, render-client or network grants. |
| GPU, if requested | May retain render-client access. Presentation in the GTK configuration runs in the window owner. |

Gecko's IPDL channels use native Unix socket pairs. Ordinary bytes can use
the [direct path](unix-direct.md). Descriptor transfer and ordered fallback
still use the kernel. The parent can pass a new [IPDL socket pair](ipc.md#descriptor-receive-outcomes)
between running workers. Shared regions carry surfaces and bulk data. The
browser uses native pthreads, clock queries and the scoped resolver. While
running, the parent samples link status through `network-srv` every five
seconds using one low-priority timer. Refreshes run off the main thread and
cannot overlap. An unavailable provider reports unknown connectivity.
This port does not implement Linux namespaces, seccomp or a Linux ABI
inside the browser.

## JavaScript and WebAssembly

SpiderMonkey checks the process's authority and reserves a code arena
before it creates any inline caches. This choice lasts for the process.
Each Firefox worker makes its own decision.

| At engine startup | JavaScript | WebAssembly |
| --- | --- | --- |
| JIT allowed and arena available | Native Baseline Interpreter, Baseline Compiler and optimizing Ion tier. Hot functions can compile on helper threads. | Native code with direct JS calls where supported. |
| JIT denied or arena unavailable | Portable Baseline Interpreter and interpreted inline caches. | Unavailable. |
| Test shell with `--portable-baseline` and JIT allowed | Portable interpreter. Native regular expressions can still run. | Native code with the C++ call bridge. |

JS, regular expressions and Wasm use [one-way code publication](process-address-space.md#generated-code).
The linker makes the last address fixups while pages are writable and
non-executable. Only successfully sealed code may run. Moving garbage
collection and debugger switches update separate data. A failed publication
leaves the code unreachable. Already running code keeps its original
calling convention.

Hardware shadow stacks stay active. The engine accounts for real calls when
unwinding mixed JS and Wasm frames. When Ion inlining is undone, SpiderMonkey
recreates missing returns with actual calls. Wasm JavaScript Promise
Integration (JSPI) remains off because it needs stack switching. Ordinary
JavaScript promises and async functions work independently of JSPI.

## Other engines and limits

- **Library isolation** uses Mozilla's RLBox for Expat, Graphite, Hunspell,
  Ogg, SoundTouch and WOFF2. During the build, the WASI compiler produces
  WebAssembly and Mozilla's wasm2c translates it to C. The Tunix compiler
  then emits native code. This works even in a process without JIT rights.
- **Graphics** uses GTK 3 and Wayland. With a suitable
  [EGL renderer](render-contract.md) Gecko can use GPU WebRender and create WebGL 1 and 2 contexts. Without a
  suitable render provider, SWGL can draw the browser on a software output.
  An EGL swap from SWGL alone does not establish GPU WebRender. Browser
  composition, page WebGL and TVVT composition have separate checks.
- **Media** can use Firefox's bundled VP8 and VP9 software decoder for video
  textures in the confined content process. This needs no additional device
  grants. The cubeb backend sends playback to [audio-srv](audio.md)
  through the native client library. Microphone input, WebRTC, external media
  plugins, encrypted playback and Linux hardware video decoding are unavailable.
- **Packed color** in WebGL 2 can retain ten bits per color component when
  uploading a 16-bit PNG to `RGB10_A2`. This uses a separate image-cache
  entry at the original size. Resizing, orientation changes, interlacing,
  animation and color-profile transforms use the ordinary eight-bit decoder.
  This does not change the desktop scanout format.
- **Scope** is an experimental port. The native process boundaries and
  regression tests do not establish parity with an upstream supported
  Firefox release.

## Validation

Run one guest at a time. Use `FIREFOX_VENDOR=amd` or `intel` for the virtual
IOMMU. A disposable regular login exercises TVVT and Quickshell. Headless
tests drop credentials before launching the browser. Test certificates
exist only in temporary profiles.

| Command | Evidence |
| --- | --- |
| `make -j32 test-firefox` | Runtime, worker policy, default profile creation, screenshots, persistent cookies and storage, TLS rejection and acceptance, native DNS, speculative lookup checks and an independent HTTPS peer across a virtual NIC. With host Node.js, also tests HTTP/2, gzip, system DoH and opt-in browser DoH. |
| `make -j32 test-firefox-uefi` | Same checks under UEFI. Use `FIREFOX_SUITE=runtime`, `headless`, `loopback`, `https` or `network` for one fixture. |
| `make -j32 test-firefox-desktop FIREFOX_RENDERER=egl` | GTK presentation through EGL, canvas and WebGL pixels, mouse, tabs, Web Worker Wasm, IndexedDB, HTTPS filtering, support snapshot, clipboard, animation callbacks, downloads and exit. Repeat with `pixman` for software presentation. |
| `make -j32 test-firefox-live` | Opt-in navigation to YouTube and Office with disposable signed-out profiles. Checks process exit and channel errors. Inspect the captured images for actual page content. |
| `make -j32 test-firefox-audio` | Start Web Audio from a click and compare the samples rendered by the virtual sound device. |
| `make -j32 test-firefox-webgl` | Requires GPU WebRender and independent WebGL 1 and 2 contexts, instancing, readback and loss/restoration. Runs selected upstream Khronos pages through the normal browser on a local HTTPS origin. |
| `make -j32 test-firefox FIREFOX_SUITE=runtime` | Shell tier assertions, inlined bailouts, debugger changes, concurrent compilation and compacting GC, mixed JS/Wasm exceptions and denial across exec. |
| `make -j32 benchmark-firefox` | First-call and repeated JS and Wasm timings, fresh and warm browser lifetimes, role observations and direct IPC endpoint counters. |
| `make -j32 benchmark-firefox FIREFOX_SOURCE=/path/to/firefox-source` | Adds CodeLoad, Splay, PDF.js and TypeScript from the matching ESR's Octane suite. |

For the live test, `FIREFOX_LIVE_NO_JIT=1` forces the existing portable
interpreter for diagnosis. `FIREFOX_LIVE_CAPTURE=1` records guest network
traffic. Treat captures as private. Live content, redirects, consent pages
and regional availability can vary.

The network fixture starts the browser with fragmentable UDP traffic queued
during [IPv4 ID recovery](network-configuration.md#ipv4-id-history-and-recovery).
The resolver must reach the test DNS server and the browser must finish the
HTTPS fetch before the queued datagrams reach the host.

The headless lifetime includes startup, local page rendering, PNG output and
shutdown. The harness captures diagnostics in a file and prints them after
the timer stops. Scrolling the firmware console during a run can otherwise
dominate the result. Five warm benchmark runs reuse a profile and filesystem
cache in the same guest.
Set `FIREFOX_CPUS` to change the headless guest's vCPU count. Results
under `build/firefox/vm/` include the serial log and `firefox.json`.
Use `package.optimization` to identify each build and compare
`package.runtime_key` across runs. This key includes supporting package
builds and the SDK runtime files, including libc and the dynamic loader.
Keep the key, boot image and CPU placement fixed when comparing Firefox
optimizations.

The sampled RSS is the maximum observed sum across the fixture process
group. It can count shared pages more than once and miss short peaks.
Endpoint byte counts describe one side of a channel and must not be added
together as network throughput.

The shell comparison runs identical, checksum-checked workloads in five
configurations. They select the C++ interpreter, portable Baseline, native
Baseline Interpreter, Baseline Compiler without Ion and normal tiering.
`spidermonkey_first_ms` reports one initial invocation per workload.
`spidermonkey_ms` reports five samples in milliseconds per invocation
after each configuration crosses the portable interpreter's call threshold.
Background compilation can continue during sampling. Compare medians within
each workload. The browser lifetime includes much more than JS.

The optional Octane workloads run in separate shell processes. Compare the
default and portable scores for each workload in `firefox.json` under
`octane.scores`. Higher is better. Compare only the same suite version.
Each score describes that JavaScript workload in isolation.

Desktop tests measure 240 intervals between `requestAnimationFrame` callbacks
after 20 warmup frames per workload. Find `animation.json` beside the
screenshots. Its top-level samples cover a grid of DOM elements. The
`webgl2` record covers a separate 640 × 360 canvas with 576 rotating cubes,
instanced drawing and depth testing. Accelerated runs require a successful
readback after the last draw. These timestamps measure browser scheduling.
They cannot tell you when each frame reached the monitor.

### Measure web application responsiveness

For an end-to-end comparison, use the Speedometer copy bundled with the
matching Firefox sources. Start a loopback server on the development host
after setting `FIREFOX_SOURCE` to the prepared tree.

```sh
python3 -m http.server 8000 --bind 127.0.0.1 \
    --directory "$FIREFOX_SOURCE/third_party/webkit/PerformanceTests/Speedometer3"
```

In a regular account in the default QEMU user network, open
`http://10.0.2.2:8000/index.html?startAutomatically` in Firefox. Keep the
browser visible in the foreground. Use **Details → Download JSON** for
per-workload times. Compare fresh profiles with the same suite, vCPU count,
display size and renderer. Stop the host server after the run.

### Inspect execution tiers

To inspect individual launches, set
`TUNIX_FIREFOX_TRACE=1` in a test session. It also delegates diagnostic
stderr to children. `SpiderMonkey pid=… event=…` reports engine selection,
entry into the portable interpreter, successful Baseline and Ion attachments
and inlined bailouts once per process and event. For each browser lifetime,
`firefox.json` groups these events by content process. Check that one process
reached both compilers, then check `no_jit_content_events` for actual
portable execution under denied rights. Leave tracing unset in everyday use.

## Updating the ESR port

Treat `ports/firefox-esr/patches/series` as the application order. Update
the source pins in `package.json` and the exact `firefox-esr-tests` dependency
together. Work from a fresh source tree under the build directory. The ports
workflow applies each patch with `-p1 --fuzz=0` and protects prepared trees
against edits. Keep new files in `overlay/` and edits to Mozilla files in
the patch that owns the behavior. Refresh dependent patches in order.

Use `make -j32 port-fetch PORT=firefox-esr BUILD_DIR=build/firefox/esr`
to prepare the sources and dependencies without compiling. Inspect any
hunk offsets. Use the printed `firefox-esr-…` directory for `FIREFOX_SOURCE`.
The package check compares the ordered filenames and hashes in the installed
manifest against the entire series, including on a binary cache hit.

| Patch | Review when upgrading |
| --- | --- |
| 01–03 | Platform selection, NSPR/NSS, vendored Rust and the crate adjustments in `tools/firefox/crates.py`. |
| 04a–b | SpiderMonkey platform helpers, startup gates and inline-cache calling conventions. Check new ways to enable tiers, including shell options and preferences. |
| 04c | Executable memory, GC relocations and linker ownership. Check every new code producer and move late fixups before publication. |
| 04d | Profiling, coverage and debug traps. Inspect new live instruction patching paths. |
| 04e | Shadow-stack anchors, OSR entry, JS/Wasm transitions and exception unwinding. Review new frame types and trampolines. |
| 04f–h | Debugger continuations, Ion invalidation and reconstruction of inlined callers. Recheck return sites, safepoints and GC roots together. |
| 04i | Opt-in diagnostics for the guest tests. Keep them independent of engine decisions. |
| 05–06 | IPC and bundled libraries. |
| 07 | GTK, Wayland, EGL and WebRender platform selection. |
| 07a–d | WebGL drawing-buffer budgets, framebuffer completeness, pixel conversion and immutable mip levels. |
| 07e–h | In-process video decoding, packed WebGL uploads, video rotation and high-depth PNG surfaces. Recheck the decoder and WebGL sides together. |
| 07i–j | Shader enumeration, initial transform feedback mode and program queries before and after linking. Detach a deleted shader while the host can still resolve its ID. |
| 07k | Texture unit and copy validation. Keep multisample queries and storage consistent with the ES 3.0 rules for integer color formats. |
| 08–09 | Browser runtime and process observation. |
| 10 | Native cubeb output, backend selection and linkage. |

After building, run the normal matrix above and the optional Mozilla
regression subset using the matching, trusted Firefox source tree.
The latter imports Mozilla's Python test metadata on the host and runs the
packaged shell as a regular user in the guest. It does not require a build
of a host JS shell.

```sh
make -j32 test-firefox FIREFOX_SUITE=upstream FIREFOX_SOURCE=/path/to/firefox-source
```

`tools/firefox/upstream.py` selects tests around the port's changed call
paths. It stops on missing families or incompatible test directives. Review
renamed or replaced cases against the new ESR before updating the selection.
The ordinary test targets need only binary packages.

### WebGL regression tests

The WebGL fixture reads the matching ESR source from the Firefox build tree.
For a binary-only install, supply `FIREFOX_SOURCE=/path/to/firefox-source`.
The EGL check reads both WebGL driver rows in `about:support` and requires
a GPU WebRender swap. The [accelerated QEMU fixture](graphics-render-plan.md#virgl-qualification)
expects VirGL on both rows. Firefox itself uses the EGL renderer selected
for its Wayland display. The fixture verifies
instanced drawing, all 1,024 red values of a packed RGB10_A2 texture and
restoration of one context while the other stays live.

| Selection | Coverage |
| --- | --- |
| Default lists in `tests/firefox/` | Shaders, offscreen canvases, extensions, rendering and API validation. Includes rotated video, high-depth PNG and large Wasm memory transfers. |
| `FIREFOX_WEBGL_LISTS=tests/firefox/extended` | Additional WebGL 1 shader and image-source tests and the full WebGL 2 texture matrix from this ESR. |
| `FIREFOX_WEBGL_LISTS=tests/firefox/shaders` | dEQP shader cases for both WebGL versions, the GLES reference checks and additional WebGL 1 validation. |
| `FIREFOX_WEBGL_LISTS=full` | Start from the ESR checkout's root list for both API versions, using the upstream version filters. Include the Tunix packed-color and Memory64 cases. |
| `FIREFOX_WEBGL_LISTS=/path/to/lists` | Isolate cases with a `webgl-1.txt` and a `webgl-2.txt`, each naming at least one test. |

The 4 GiB memory tests use the upstream pages. The 16 GiB pages in this ESR
use a superseded Wasm constructor and pass byte offsets outside WebGL's
32-bit element-offset range. In `full` mode the fixture adapts the six pages
in the disposable image to use the shipping Memory64 API and a view of the
last 4 GiB. The transfer operations and expected values stay intact.
`webgl-memory64.html` checks the high address and a low-address guard independently.

The harness reports passed, skipped and failed assertions separately and
rejects incomplete runs. Its progress bar advances by page, with half of
the bar reserved for each WebGL version. The host checks for inactivity
so a long suite can finish on a slower GPU. The renderer's results directory
contains `firefox.log` with individual errors. A successful run records
the page and assertion counts under `conformance` in `animation.json`,
alongside the raw callback intervals. These tests do not establish Khronos
certification.
