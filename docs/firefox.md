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
| Use a VirGL-capable host for EGL and WebGL | `make -j32 demo FIREFOX=1 QEMU_VIRGL=1` |
| Require saved binaries for the entire image | `make -j32 demo FIREFOX=1 TPKG_BINARY_ONLY=1` |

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

A source build uses the Tunix GNU cross compiler, the Linux-hosted Tunix Rust
slot and Mozilla's vendored crates. Have GCC, G++, Python, Perl, GNU Make,
pkg-config, Autoconf 2.13, NASM, LLVM/Clang 22 with libclang, bindgen and
cbindgen on the host. Known working tool versions include NASM 3.01,
bindgen 0.72.1 and cbindgen 0.29.4. The build searches `bin` and `usr/bin` under
`FIREFOX_HOST` (default `build/firefox/host`). Set `RUST_CROSS_DIR` for a
nonstandard compiler workspace. A binary hit needs neither cross Rust nor
Mozilla's build tools. Source builds also fetch the pinned x86-64 Linux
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
still use the kernel. Shared regions carry surfaces and bulk data. The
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
- **Graphics** uses GTK 3 on Wayland. WebRender rasterizes with SWGL and
  can present tiles through EGL and GLES 2. A software output needs no
  render grant. With VirGL, a page can separately obtain a WebGL 1 context.
  The tested profile supports basic shader drawing and pixel readback.
  WebGL 2, full GPU WebRender and WebGL conformance remain unqualified.
- **Media** has no audio backend. WebRTC, external media plugins, encrypted
  playback and Linux hardware video decoding are unavailable.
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
| `make -j32 test-firefox` | Runtime, worker policy, default profile creation, screenshots, persistent cookies and storage, TLS rejection and acceptance, native DNS, speculative lookup checks and an independent HTTPS peer across a virtual NIC. With host Node.js, also tests HTTP/2 and gzip. |
| `make -j32 test-firefox-uefi` | Same checks under UEFI. Use `FIREFOX_SUITE=runtime`, `headless`, `loopback`, `https` or `network` for one fixture. |
| `make -j32 test-firefox-desktop FIREFOX_RENDERER=egl` | GTK presentation through VirGL, canvas and WebGL pixels, mouse, tabs, Web Worker Wasm, IndexedDB, HTTPS filtering, support snapshot, clipboard, animation callbacks, downloads and exit. Repeat with `pixman` for software presentation. |
| `make -j32 test-firefox FIREFOX_SUITE=runtime` | Shell tier assertions, inlined bailouts, debugger changes, concurrent compilation and compacting GC, mixed JS/Wasm exceptions and denial across exec. |
| `make -j32 benchmark-firefox` | First-call and repeated JS and Wasm timings, fresh and warm browser lifetimes, role observations and direct IPC endpoint counters. |
| `make -j32 benchmark-firefox FIREFOX_SOURCE=/path/to/firefox-source` | Adds CodeLoad, Splay, PDF.js and TypeScript from the matching ESR's Octane suite. |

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

Desktop tests download 240 intervals between `requestAnimationFrame` callbacks
while the page updates a grid of DOM elements. Find `animation.json` beside
the screenshots in the renderer's results directory. These timestamps measure
browser scheduling. They cannot tell you when each frame reached the monitor.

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
| 05–09 | IPC, bundled libraries, graphics, browser runtime and process observation. |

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
