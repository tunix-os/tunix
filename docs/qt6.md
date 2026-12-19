# Qt 6 and native QML {#qt6_port}

Tunix packages Qt 6.11.3 and Quickshell 0.3.2 as native applications and
libraries. See the [panel guide](tvvt-shell.md) to start a session. QtDBus
uses the [Tunix D-Bus packages](desktop-bus.md) for desktop services. Neither
a Linux compatibility mount nor a Linux service manager is required.

## Cross build

| Input | Where it runs | Purpose |
| --- | --- | --- |
| Qt Base, Shader Tools and Declarative generators | Build host | `moc`, `uic`, `rcc`, `qtwaylandscanner`, `qdbusxml2cpp`, `qdbuscpp2xml`, `qsb`, QML type registration, import scanning and ahead-of-time compilation |
| Qt Linguist | Build host | Optional `lrelease` compiler for translated menus and messages |
| `qt6-l10n-tools` | Tunix | Native `lrelease-qt6` and `lconvert-qt6` for on-device builds |
| Qt Base and SVG | Tunix | Core, Concurrent, Network, DBus, Test, GUI, Widgets, OpenGL, Wayland QPA, TLS and image plugins |
| Qt Shader Tools and Declarative | Tunix | QML and JavaScript, Qt Quick, Controls, Shapes, layouts, effects and QML imports |
| Quickshell | Tunix | Wayland panels, popup surfaces, task models, subprocesses and instance IPC |
| `qml6-module-tunix-system` and `tvvt-shell` | Tunix | Native models and the packaged TVVT layouts |

Use the [host build prerequisites](ports.md#wayland-packages), CMake, Ninja,
a C++20 host compiler, host `libdbus-1-dev` and the
[GNU target runtime](native-toolchain.md). The host Qt tools link to the
host D-Bus library. The target uses the separately packaged Tunix build.
The Tunix build of `libstdc++6` must be at least `0:15.2.0-2`. That revision
uses the same monotonic clock as pthread deadlines. If an older checkout
has only pre-change compiler products, refresh the packages or regenerate
the cross products with `make -j32 gnu-packages`. Ordinary port builds do
not bootstrap GCC.

```sh
make -j32 ports-stage PORTS="tvvt-shell"
make -j32 ports-plan PORT=tvvt-shell BUILD_DIR=build TPKG_BINARY_ONLY=1
```

`tools/qt_host.py` builds matching generators only on a source build. It uses
the pinned release archives and the scanner correction in `ports/qt6-base/host`.
Profiles using the same local tpkg cache share generators under
`host-tools/qt-host/` in that cache. Keep this cache local to a compatible
build host. The generator lock and module fingerprints allow a panel rebuild
to reuse tools prepared by a desktop test. Target patches live
under each recipe's `patches/` directory. The scanner handles nullable Wayland
proxies at the wrapper boundary. The target needs no interposed libwayland
functions.

For a new port, use the `cmake-ninja` build system, set `cxx` to true, and
choose `qt_host_tools` and the matching build dependency. Keep target programs
out of configure probes. See `ports/qt6-probe/package.json` and
`tests/qt6/CMakeLists.txt` for working examples.

| Need | Host tool selection | Build dependency |
| --- | --- | --- |
| Core, GUI or Widgets | `qt6-base` | `qt6-base-dev` |
| Shader packages | `qt6-shadertools` | `qt6-shadertools-dev` |
| QML and Qt Quick | `qt6-declarative` | `qt6-declarative-dev` |

For CMake translation catalogs set `qt_linguist` to true alongside `qt_host_tools`.
The recipe receives the absolute path in `TUNIX_LRELEASE`. A separate
cache key covers the Qt Tools source, patches, host Qt and generator helper.
For resource-only data recipes use `qt_host_tools` with `{qt_host}/libexec/rcc`
in the install command. Desktop icons use freedesktop theme directories instead.
The host runs `gtk-update-icon-cache` during packaging to index the SVG
files. Qt SVG and GTK’s LunaSVG pixbuf loader rasterize the same artwork
at the requested size.

Runtime recipes must include the QPA plugin (`qt6-wayland`), QML imports
and dynamically discovered plugins they use. ELF dependencies alone cannot
discover these. Headers, static objects and linker names ship in development
packages. Build-host generators stay on the host.

The Qt modules, Quickshell and compiled QML use private interfaces or
versioned generated data. Pin those dependencies to the matching upstream
release (`=6.11.3`). A packaging revision can still ship compatible fixes.
Applications using only public interfaces can use ordinary ABI and minimum
version constraints.

## How Qt uses Tunix

| Operation | Path and constraints |
| --- | --- |
| Workers and deadlines | QThread uses native pthreads. Worker counts observe affinity. QMutex and QSemaphore use [adaptive waits](pthread-runtime.md) on aligned private words. Short waits use libc's qualified CPU policy, then park on a futex. Deadlines use `CLOCK_MONOTONIC`. |
| Event delivery | Each Unix event dispatcher combines read, write and exception watches per descriptor in one epoll set, including the wake pipe. If subscription fails, the whole set falls back to poll. Nested dispatch that excludes socket notifiers waits on the pipe only. |
| Shared preferences | `QSettings::sync()` checks file identity, size and nanosecond modification and change times. A cache hit takes one stat. A same-length atomic replacement with a preserved mtime still invalidates the cache. |
| Files and directories | QFileSystemWatcher subscribes to [inotify](fsnotify.md) through QSocketNotifier. It tracks hard-link names independently and rechecks watched paths after queue loss. |
| Child processes and plugins | QProcess uses COW fork, pipes and exec. QLibrary requests eager binding. Both startup and runtime loading use [checked SysV symbol lookup](runtime-loader.md#interpreter-search-and-symbol-publication). |
| IPC | QLocalSocket and QLocalServer use pathname Unix sockets. The panel attaches to the compositor's private Wayland connection once. Applications inherit the public display name. |
| Network | QHostInfo uses the libc resolver. TCP, UDP and OpenSSL use libc sockets backed by `network-srv`. QNetworkInterface reads attachment-qualified IPv4 and IPv6 snapshots through inspect-only descriptors. |
| Rendering | Qt's Wayland plugin presents raster buffers or requests EGL through Mesa. Qt Quick selects software or the OpenGL RHI. Neither the panel nor a Qt client acquires modesetting authority. |
| CPU | The [SDK](ports.md) supplies the Tunix ISA baseline and CET shadow-stack requirement. Optional routines remain feature-selected. The kernel never runs a Qt compiler or a scene graph. |

Choose explicit IPv4 or IPv6 endpoints for listeners. Tunix uses separate
families. The port does not provide Linux multicast-interface selection,
per-datagram source and hop controls or Linux-specific interface ioctls.
The Quickshell build omits the Linux NetworkManager, PipeWire, Polkit, PAM,
tray and notification providers, X11, compositor-specific IPC, direct
screen capture and session-lock implementations. The Tunix model presents
network information without granting configuration rights.

## Qt desktop integration

TVVT selects `QT_QPA_PLATFORMTHEME=tunix` for its Wayland session.
Qt Widgets applications can inherit the shared palette, accent and font
without linking to TVVT Settings. Follow palette roles for live changes.
Overriding them in a style sheet takes precedence.

| Package | Application use |
| --- | --- |
| `tunix-qt-theme` | TVVT platform plugin, settings watches and icon paths |
| `papirus-icon-theme` | Light and dark icons through `QIcon::fromTheme` |
| `qt6-jpeg-plugin` | Decode and encode with `QImageReader` and `QImageWriter` |
| `tunix-xdg-utils` | Open files and query MIME associations through [GIO](gvfs.md) |

See [Files](file-manager.md) for the Qt/GLib event loop and
[Search and launch](launcher.md) for integration with the panel.

## JavaScript execution

| Mode | Selection | Lifetime |
| --- | --- | --- |
| Packaged QML | `qt_add_qml_module` runs host generators. | Cached units travel in the target module and use normal image permissions. |
| QV4 JIT | An eligible engine compiles hot functions and regular expressions. | Finish all fixups in a private RW/NX draft. Seal the entire allocation RX before installing an entry point. Independent functions have separate page ownership. |
| Interpreter | Set `QV4_FORCE_INTERPRETER=1`, decline JIT, or encounter an allocation or publication failure. | The current function can keep executing without generating new code. A failed compilation does not keep retrying at every call. |

The [VM publication contract](process-address-space.md#generated-code) covers
fork, revocation, reclamation and TLB invalidation. The runtime must stop all
calls before unmapping a batch. Each successful call into generated code
uses the normal ABI and shadow stack. Code publication grants no new service
rights. Profile administrators should read the [jit-code policy](capability-profiles.md#generating-executable-code)
before enabling it. QML configuration executes with the permissions of the
process loading it. Treat it as application code.

## Native imports

Use `import Tunix.System`. Qt owns the Wayland event loop. The models join
that connection on the GUI thread. They need no secondary display or blocking
registry round trip.

| Object | Interface |
| --- | --- |
| `Desktop` | Workspace list model. Roles are `workspaceId`, `workspaceName`, `ordinal`, `outputNames`, `selected`, `hidden`, `urgent` and `canActivate`. Use `activate(workspaceId)`. Names and positions may change. |
| `OutputWorkspaces` | Set `sourceModel: Desktop` and `outputName` for one filtered list. `selection` is its current row. `step(direction)` visits an adjacent workspace. |
| `Desktop.monitors` | Completed snapshots of slot ID, output name, logical geometry, refresh in millihertz and retained terminal. Match live screen names and ignore detached slots and placeholder screens. |
| `Desktop.panel` | True when the private shell global is bound. `action(name, argument)` returns whether the request was queued. Wait for `actionFinished(name, error)`. Loss of the connection cannot prove a mutation failed. |
| `Desktop.accent`, `accentInk` | Live account accent and text color for filled controls. |
| `Telemetry` | Shared asynchronous sampler per QML engine. `cpuCount`, `cpuPercent` (−1 until sampled), `memoryBytes`, `availableBytes`, `rootBytes` and `rootAvailableBytes`. Zero total denotes unavailable data. |
| `Telemetry.interfaces` | Read-only link list with opaque ID, name, MTU, state, loopback status, IPv4 and preferred IPv6 addresses and frame counts. `networkError` is zero or an errno. |
| `Telemetry.interval` | Automatic update interval in milliseconds, zero to stop. `refresh()` requests a new sample and inventory. Overlapping requests coalesce. |

The stock panel shares one minute clock and sampler across monitors. CPU
and memory update every two seconds. Storage and network observations run
on workers every ten seconds or when requested. With all monitors detached,
the shell suspends automatic samples and the clock. See [desktop validation](tvvt-validation.md)
for the guest checks and benchmark.
