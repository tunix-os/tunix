# Native ports and C SDK {#native_ports}

Tunix ports are source builds against Tunix's own libc, CRT and kernel ABI.
They do not provide Linux binary compatibility. Compilation and build tools run
on the development host; target programs run in Tunix. Port tooling requires
Python 3.12 or later for safe archive extraction and host `zstd` for packages. No container is required.

For Rust, see the [native compiler, Cargo and offline project workflow](rust.md).
Demo and live USB select the native Rust packages. Bootstrapping them is
an explicit build step on hosts without prebuilt archives.

The demo's `tzdata` package compiles a checksum-pinned IANA release with host
`zic`. It installs leap-free TZif data and aliases under `/usr/share/zoneinfo`.
The package contains no host executables. [IANA Time Zone Database](https://www.iana.org/time-zones)

## Commands

```
make -j32 sdk
make ports-list
make ports-plan BUILD_DIR=build PORT=bash
make -j32 ports-optimization BUILD_DIR=build PORT=bash
make port-fetch PORT=bash
make -j32 port-build PORT=bash
make -j32 port-test PORT=bash
make demo PORTS="bash"
```

Select parallelism for the build host. Use `BUILD_DIR` to isolate a build
profile and `SDK_DIR` to override the SDK output. Demo recreates its selected
root image. Refresh an existing persistent root explicitly to install a new layout.

Use `PORTS_FEATURES` to pass space-separated `port.feature=on` or
`port.feature=off` choices to the planner and builder. For example,
`make -j32 ports-plan PORT=mesa PORTS_FEATURES=mesa.devices=off` selects the
software-only build used by the [render fixture](render-contract.md).
Feature choices are part of the package cache key. A lock already fixes
them, and the recovery image selects its own checker features.

| Demo disk contents | Packages and behavior |
| --- | --- |
| Shell and utilities | GNU coreutils, [archive and text tools](archive-tools.md), [terminal libraries, bc and zsh](terminal-userland.md), [Vim](vim-port.md), [OpenSSL and HTTPS clients](https-ports.md), [pager, editor and disk tools](wave7-tools.md), and [tpkg](tpkg.md). Disk startup prefers zsh. BusyBox provides `/bin/sh` and the embedded recovery shell. |
| Build tools | [GCC/G++, Clang, LLD and LLVM](native-toolchain.md), Rust, Cargo, Clippy, rustfmt, CMake, Autoconf, Automake, Bison, Flex, Libtool, M4, Patch, Perl, pkgconf and Texinfo. |
| Desktop | TVVT, Quickshell and the [font collection](#font-packages). Use `FIREFOX=1` to include [Firefox ESR](firefox.md). |
| Build libraries | GMP, MPFR, MPC, Libarchive, Libsolv and SQLite. |
| System tools | ripgrep (`rg`), htop, dosfstools, e2fsprogs and GRUB. See [build and installation tests](userland-waves.md). |

`PORTS` puts packages under `/usr` on disk. Explicit `PORTS=` selects a
bootstrap-only demo. The normal shell searches `/usr/bin` before `/bin`.

For a previously installed disk, copy the new service/driver paths from the
matching staged build while the filesystem is mounted offline in Linux. Preserve
user data and `/etc`; the existing `root-update-tools` target updates commands,
not this complete layout. Do not assume copying a new kernel refreshes disk
binaries. Fresh `root-reset`/demo images already contain the matching layout.

## Reading manuals

| Command | Purpose |
| --- | --- |
| `man ls`, `man 8 usermod` | Use mandoc to read a page by name or section. Press **q** to quit the pager. |
| `man -w usermod` | Locate the installed page. |
| `info`, `info gawk` | Open GNU Info's directory or a named manual. |
| `makewhatis /usr/share/man` | Build or refresh the optional search database as root after package changes. |
| `apropos password`, `whatis usermod` | Search an indexed tree by keyword or name. |

Ordinary page lookup works without an index. Install roff sources under
`/usr/share/man/manN/` and Info files under `/usr/share/info/`. Keep them
in the originating package when upstream installs them. The image builder
merges Info directory entries. Packages must not own the shared index.

Reduced binary ports can ship pinned, data-only `-doc` packages alongside
the program. The demo includes these for binutils, coreutils, e2fsprogs, gawk, M4,
patch, pkgconf and SQLite. Keep the source version and checksum aligned
when updating the corresponding binary. Upstream manuals can describe
features outside the Tunix port. `tunix-manpages` supplies native pages.

For a new Tunix command, add an mdoc page under `userspace/man/` and
register its destination in `ports/tunix-manpages/package.json`. Use
section 1 for user commands, 5 for file formats and 8 for administration.
Update the task index in `tunix.7` if the command introduces a workflow.
Run `make -j32 test-ports` and check the installed page with `man` in a guest.

## Font packages

The demo installs the `fonts` metapackage. To build a smaller desktop, select
individual families in `PORTS`. The terminal, Qt and GTK use the same
system fonts. Use `fc-list : family` to list installed families and
`fc-match 'JetBrains Mono'` to check which file Fontconfig selects.

| Use | Examples |
| --- | --- |
| Terminal and source code | `fonts-firacode`, `fonts-hack`, `fonts-inconsolata`, `fonts-jetbrains-mono` |
| Interface and documents | `fonts-cantarell`, `fonts-inter-variable`, `fonts-lato`, `fonts-linuxlibertine`, `fonts-open-sans` |
| Document layout compatibility | `fonts-crosextra-caladea`, `fonts-crosextra-carlito`, `fonts-liberation` |
| Language and symbol coverage | `fonts-noto-core`, `fonts-noto-cjk`, `fonts-noto-color-emoji`, `fonts-unifont` |

The Debian imports use pinned architecture-independent archives. The
importer selects fonts and licensing data without running package scripts.
Read `/usr/share/doc/<package>/copyright` for each family's license.
`make -j32 test-fonts` checks actual font matching in a guest.

## SuperTuxKart 1.5

Build the [VirGL-capable QEMU fork](graphics-render-plan.md#virgl-qualification)
once with `make -j32 qemu-build QEMU_VIRGL=1`. Then run
`make -j32 demo SUPERTUXKART=1`. This selects accelerated graphics by default
and adds two native packages to the usual demo.

| Package | Contents |
| --- | --- |
| `supertuxkart` | [Game executable and built-in data](https://github.com/supertuxkart/stk-code/releases/tag/1.5), desktop entry, icons and `man 6 supertuxkart` |
| `supertuxkart-data` | [Full 1.5 asset archive](https://github.com/supertuxkart/stk-assets-mobile/releases/tag/1.5), including tracks, karts, audio and asset credits. Allow about 656 MiB for this download. |

The first build fetches and verifies the archive automatically if the data
package is missing. `TPKG_BINARY_ONLY=1` requires both packages in the cache
and stops before downloading sources. Check with
`make -j32 ports-plan SUPERTUXKART=1`. The data package keeps credits beside
the assets and collects them in `/usr/share/doc/supertuxkart-data/copyright`.

Launch **SuperTuxKart** with **Super+Space** and create an offline player.
For a quick race from the terminal, run
`supertuxkart --windowed --race-now --track=lighthouse --numkarts=3`.
Use the arrow keys to drive and **Esc** to pause. A fresh demo image resets
saved games and preferences along with the rest of the home directory.

The game uses SDL2 on Wayland, desktop OpenGL through Mesa, and MojoAL
through SDL2 and `audio-srv`. Keyboard and mouse work with the current SDL
port. Gamepads, haptics and Vulkan are unavailable. Server discovery uses
libc address lookups, the configured STUN list and direct port queries.
The network service does not expose raw DNS SRV/TXT lookups.

## SDK contract

`make sdk` exports `BUILD_DIR/sdk/bin/x86_64-unknown-tunix-*`, a sysroot and
`sdk.json`. Copy the entire directory to relocate it. Host GCC/binutils, Python
and pkg-config are still required: this is not a bundled compiler distribution.
The metadata records compiler/binutils versions and ISA/LTO flags. Compiler version
mismatches require rebuilding the SDK, especially for GCC LTO archives.
Use whitespace-free build/SDK directories for upstream builds and pkg-config.

SDK C compilation uses hosted builtin optimization, so fixed-size memcpy and
similar operations can become ordinary loads/stores. Libc, CRT, loader and native
service builds retain their existing freestanding boundaries. This compiler mode
neither enables host header/library discovery nor promises a complete C/POSIX
runtime; callers may explicitly pass `-ffreestanding` when appropriate. Native
stdint definitions use compiler type/limit macros, so hosted mode never needs
a Linux libc integer header. Out-of-line memory calls retain libc IFUNC dispatch.

The C compiler wrapper provides compile/preprocess, partial links, static PIE,
dynamic PIE and PIC shared-library links. Default executable links use
`/lib/ld-tunix.so` and `libc.so.1`; `-static-pie` selects static libc. PIC avoids
executable COPY relocations for shared libc data. CRT entry precedes archives;
partial and shared links do not acquire executable entry code. `-pthread` and
`-ldl` use the native libc implementations, not independent runtime copies.

Compiler-owned headers are allowed; ambient host libc include/library paths are
excluded. Requested libraries are resolved explicitly from build-tree search
directories and the target sysroot, so GCC cannot silently satisfy `-lm`,
`-lstdc++` or other unported libraries from its host installation. Compiler-owned
libgcc arithmetic helpers remain allowed. The target pkg-config wrapper searches only sysroot `.pc` directories
and adds the sysroot to target `/usr` paths. Public headers come from
`userspace/include` and `include/tunix`; kernel-private headers are not exported.
See the [native toolchain](native-toolchain.md) for GCC and libstdc++ on Tunix.

For [device inventory and hotplug](device-management.md), include
`<tunix/device_manager.h>` and link with `-ltunix-device`. The SDK and
`tunix-devel` provide the archive and linker name. The runtime library is
part of the boot-matched core.

Libc startup, loader bootstrap and IFUNC primitives retain their non-LTO
boundaries. SDK export resolves static libc's internal LTO into a native partial object
before archiving it. This preserves the public ABI when hosted application LTO
later creates calls such as puts/fwrite; it does not expose runtime IR to that
application's dead-code pass.

Internal runtime and client LTO remain enabled,
and section GC still removes unused code. CRT entry remains a separate native
object, not an archive member. Static executables can retain more runtime code
than cross-program libc LTO; normal shared-library ports are unaffected. Development defaults to non-LTO; demo inherits production LTO.
The SDK preserves the normal CPU baseline, CET and capability-selected memory
primitives. See [optimization](build-lto.md) and [loading](runtime-loader.md).

Shared libc uses demand-paged immutable image mappings: clean complete pages
share the canonical cache across processes, while relocations/data become private
through COW. Startup dependencies and `dlopen` use the same path. Partial segment
pages and BSS retain zero-fill semantics. See [image ownership and limits](runtime-loader.md#demand-paged-images)
for leases, accounting and reclamation. Existing services and recovery retain
their static build profiles.

Build/install children use umask 022, independent of the development shell.
Explicit upstream private-directory modes remain intact; manifests continue to
reject conflicting content or modes rather than hiding collisions.

## Recipes and sources

Recipes live at `ports/<name>/package.json`, with schema version 1 and a matching
`name`. Supported source kinds are:

* `archive`: `url` and `sha256`, with optional ordered `upstream_patches` entries
  containing `url`, `sha256` and `strip` (default 1). Optional `files` entries
  supply separately verified assets using `path`, `url` and `sha256`. The
  destination must be a new file under an existing source directory.
* `submodule`: repository-relative `path`; its staged gitlink supplies the pin.
  An explicit `commit` can instead be required. The checkout must match; the
  runner never changes its branch or resets edits.
* `gcc-product`: a split output of the GNU cross and native compiler builds.
  GCC, libgcc and libstdc++ have independent package ownership and use the same
  pinned target port. The [native toolchain](native-toolchain.md) describes the seed.
* `rust-product` identifies a saved binary from the [Rust build](rust.md).
  The compiler, SDK and ripgrep share release pins in `ports/rust/sources.json`
  and one output catalog in `tools/rust_products.py`. Each output has a
  separate manifest, dependency list and ABI check.
* `local`: repository-relative source for native ports. Content edits are
  fingerprinted, and builds operate on prepared copies. Use `source.files`
  with `repo_path` and a destination `path` to pin additional repository files.

The default for new third-party ports is a release archive with Tunix patches.
Keep forks/submodules for substantial active adaptations. Bash's source entry
uses `metadata: "upstream.json"` to reuse its existing archive/upstream-patch pins.
That compatibility form resolves to ordinary archive metadata in the package's
provenance record.

`patches/series` lists local patches in order, one filename per line. Blank lines
and comments are allowed. Apply patches to a prepared source copy with no fuzz;
failure stops preparation. Downloads are checksum-verified before publication,
and reused cache entries are verified. Lzip releases require the host `lzip`
decoder; decoded tar data passes through the same safe extraction filter. Release trees are never patched in place.
Modified prepared trees are refused and preserved: export changes into the patch
series, then move the edited tree aside before preparing the new source identity.

Other recipe fields:

| Field | Meaning |
| --- | --- |
| `package_version` | Upstream release, independent of recipe schema `version`. Split packages inherit it. |
| `package_epoch`, `package_revision` | Optional integer ordering override and packaging revision. Both default to zero. |
| `build_dependencies`, `runtime_dependencies` | Build inputs and guest requirements. Both accept [version relations](tpkg.md#dependency-versions) including ranges and alternatives such as `tool>=3.0,<5.0 \| alternate`. |
| `abi_revision` | Nonnegative integer for incompatible changes beyond ELF symbols. Defaults to zero. Split outputs can override the inherited revision. |
| `dependencies` | Legacy shorthand for the same build and runtime dependencies |
| `host_tools` | Required executables already installed on the build host |
| `host_cflags` | Flags for host generators, separate from target flags |
| `qt_host_tools` | Select [Qt host generators](qt6.md#cross-build) through `qt6-base`, `qt6-shadertools` or `qt6-declarative`. Data recipes can use `{qt_host}/libexec/rcc` in install commands. |
| `qt_linguist` | With CMake and `qt_host_tools`, set to true to build the matched host `lrelease` and pass it as `TUNIX_LRELEASE`. Only opted-in ports depend on the translation tool. |
| `build_system` | `configure` (default), `configure-in-tree`, `configure-simple`, `openssl`, `cmake`, `cmake-ninja`, `meson`, `make`, `data`, [`cargo` and `rust-product`](rust.md), [`llvm`](native-toolchain.md#clang-and-llvm), [`firefox`](firefox.md), or [`gcc-product` and `native-product`](native-toolchain.md) |
| `configure_args`, `make_args`, `install_args` | Argument arrays; no implicit shell evaluation |
| `cflags`, `ldflags` | Additional target flags |
| `install_target` | Upstream install target; defaults to `install` (OpenSSL uses `install_sw`) |
| `install_files` | Explicit reduced-profile files: `from`, `to`, optional `source` and octal `mode` |
| `install_commands` | Trusted host-tool argument arrays after install; `{destdir}`, `{recipe}`, `{source}`, `{output}`, `{sdk}` expand to absolute paths |
| `test_dependencies` | Extra target packages staged for a test only |
| `guest_test` | Host orchestration command; `{build}` and `{sdk}` expand to workspace paths |
| `package_name`, `subpackages` | Primary binary name and named additional outputs from the same build |
| `optimization` | Target level, LTO policy and optional training workload. See [package policy](build-lto.md#package-policy). |
| `source_date_epoch` | Reproducible-build timestamp, default zero |

### Cross-compilation environment

Make recipes with `"cxx": true` receive Tunix-targeting `CC` and `CXX`
commands pointed at the isolated SDK dependency view.

Configure uses explicit build/host triplets and `/usr` directories. Place only
native-evidence-backed answers in `config.site`; a successful host probe is not
evidence of a target feature. Packages supply their own config.sub/Libtool changes
where required. Git bootstrap generators and other build systems can be added
through further adapters; they are not inferred from a source checkout.
`TUNIX_SYSROOT` names the private target dependency view for configure-site
answers that need a target header path. Host generators such as `tic` may
produce data through `install_commands`; target executables must never be used
as build-host generators. Their outputs still pass the normal payload audit.

### Binary package splits and ownership

Each split output gets an independent manifest and archive. The base build
produces the outputs together. Package selection controls which outputs enter
an image. Debug packages depend on a capability identifying the exact stripped
binary and use `/usr/lib/debug` paths. Run `make -j32 port-build PORT=sqlite3-dbgsym`
to build the SQLite symbol package explicitly.

The source port name selects the build recipe. Its outputs are named and staged separately:

| Recipe field | Packaging effect |
| --- | --- |
| `package_name` | Name the primary binary package when it differs from the source port. |
| `subpackages` | Define additional outputs by full binary package name. Outputs can depend on siblings from the same build. |
| `paths` / `globs` | Move exact paths or matching files into that output. |
| `debug` | Extract detached symbols. |

Lockfiles and the image ownership database use binary package names. A saved
native product can carry split rules and its packaging revision in
`package-outputs.json`, allowing repackaging without recompilation.

Use Debian's binary name for the corresponding library ABI or application,
using trixie amd64 for the initial inventory. Check the matching Debian
packaging when Tunix uses a newer ABI or compiler major.
The runtime package owns the versioned library and its SONAME link. The
development package owns the bare linker name, public headers, static archives
and build metadata. Private modules opened at runtime stay with their loader.
The demo selects development packages and leaves detached symbols separately
installable. The [package inventory](tpkg.md#native-libraries) lists the current
outputs and explains the static zstd exception.
See [Debian's shared-library policy](https://www.debian.org/doc/debian-policy/ch-sharedlibs.html).

### Reusing native builds

Native-product recipes can reuse a saved guest build from `GNU_NATIVE_BUILD`
(default `build`) when its recorded source, build recipe, SDK and output hashes
match. For those already linked artifacts the consuming SDK may select different
LTO flags and archive wrappers. The target and other SDK settings must match.

The test runner must boot Tunix or invoke an existing guest harness. It must not
execute a target binary on Linux. Missing test declarations are errors rather
than successful empty tests. The [Bash package](bash-port.md) installs the dynamic shell, its native Readline
dependency, startup settings, a loadable builtin, manual and license.

Existing `bash-build` and `busybox-build` also accept `PORT_SDK=/absolute/sdk`
to qualify their static profiles through the exported compiler. Their default
legacy native wrapper remains supported; the BusyBox reviewed applet list is
unchanged. Both paths fingerprint SDK contents when selected. The Bash legacy
and recipe workflows share immutable download/checksum helpers.

## Staging and ownership

Prepared sources and builds live under `BUILD_DIR/ports`; downloads under
`BUILD_DIR/distfiles`; packages under `BUILD_DIR/packages/<name>`. Each package
has a `root` payload and `manifest.json` recording resolved source provenance,
build key, recipe, host tools, file hashes, modes, symlinks and hard links.

The [tpkg artifact cache](tpkg.md) keeps verified binary packages across build
directories. `make ports-plan` explains the current demo selection. Staging
checks the producer request, imported symbols and consumed build files.
A change to a library's implementation can leave its dynamic clients intact.
The public interface records exact symbol versions. A default definition also
serves unversioned references. A library reached via an [origin-relative
search](runtime-loader.md#dependency-search) can ship privately in the same
package. Its external dependencies remain visible to the solver. Private
libraries never supply system-wide SONAMEs.
Source builds and port tests use exact build keys.

After all outputs reach the package cache, the builder removes that build’s
compiler work directory and private SDK copy. Failed builds retain both for
diagnosis. Use `TPKG_KEEP_WORK=1` to inspect a successful build too.
Source archives, prepared source trees and saved native products are separate.
A package cache hit still skips compilation.

Each source build snapshots the SDK and selected inputs into a private sysroot.
Linux inotify watches record files opened there, including the compiler's
headers, the linker's archives and inputs to host generators. Keep all such
inputs in the declared graph. Ambient host files, conditional probes for
absent files and changes to source-level semantics need explicit recipe or
ABI revision updates.

SDK publication and port snapshots synchronize through an SDK lock; builds in
one workspace serialize through its workflow lock. Upstream Make compilation
uses the inherited jobserver without Tunix's command-line variable overrides.

`make ports-stage PORTS="..."` creates `BUILD_DIR/ports-root` and an ownership
index from the selected dependency closure. Reassembly drops deselected files.
Conflicting contents/modes and installs through parent symlinks are refused;
hard links and literal target symlinks are preserved. Native ELF payloads are
checked for PIE/shared form, SHSTK, the native interpreter and unsupported host
or versioned/COPY-relocation conventions.

Fresh root assembly merges this payload with the base inventory and verifies
the formatted disk files against the complete staging tree. Recovery contents
must remain present. Use [native tpkg transactions](tpkg.md) to update an
existing installation.

## Qualification

`test-ports` exercises archive checksums, patches, dependency cycles, cache
invalidation, source preservation, reassembly and conflicting/link destinations.
Its ELF fixtures compare static and dynamic links, provider changes, optional
build inputs, cached alternatives, saved products and legacy archive migration.
`test-sdk-tools` copies the SDK outside the checkout and checks real compilation,
ELF properties, partial links, host-path rejection and pkg-config isolation.

`test-sdk` and `test-sdk-uefi` install a native fixture on disposable disk roots.
It checks startup dependencies in `/usr/lib`, allocation/errno across libraries,
an explicit-path plugin, constructors, per-thread module TLS, fork/exec of a
static program and quiescent dlclose. `port-test PORT=bash` additionally executes
the packaged shell. Host loader tests cover pathname fallback errors and the
startup-to-runtime TLS resolver path. Existing shell, service hardware/fallback
and LTO qualification remain required after changing runtime boundaries.

The SDK hosted/builtin policy follows [GCC's C dialect options](https://gcc.gnu.org/onlinedocs/gcc/C-Dialect-Options.html).
`test-sdk-tools` checks inline fixed-size copies, retained out-of-line dispatch,
explicit freestanding opt-out and native static-runtime archives. The native
SDK fixture also runs a static pthread/TLS/memory consumer, rather than only
checking its ELF headers.

GNU Info manuals share `/usr/share/info/dir`. Package assembly ignores each
package's generated menu and uses the host `install-info` tool to generate one
index from the installed primary `.info` manuals (including compressed manuals).
Package ownership records mark this index as generated. Ordinary file/mode
collisions remain errors; root-image staging copies the assembled index normally.
Install `install-info` on the build host when selecting ports with Info manuals.

### Filesystem monitoring

The guest's [inotify](fsnotify.md) API ships in libc. The `inotify-tools`
recipe packages `inotifywait`, `inotifywatch`, `libinotifytools0` and
`libinotifytools0-dev` from the C++ 4.25.9.0 release. The tools read limits
through Tunix sysctls. Qt Core and GIO use libc directly. Run
`make -j32 test-inotify` for a native test of all three consumers.

### Mesa development packages

Mesa 26.3.1 builds with host Meson, Ninja 1.13 or newer, Bison, Flex, and
Python with Mako, packaging and PyYAML. The Meson adapter uses the same isolated
target dependency view as other ports. Seed the Tunix cross compiler
and C++ runtime packages first. `make -j32 port-build PORT=mesa-dev`
produces the following packages. Demo includes `mesa-dev` and its runtimes.

| Package | Interface |
| --- | --- |
| `mesa-libgallium` | Shared dispatch and the softpipe and VirGL backends |
| `libegl-mesa0` | EGL 1.5 with Wayland, X11 and surfaceless displays |
| `libgles2` | OpenGL ES entry points in `libGLESv2.so.2` |
| `libgl1` | Desktop GL and direct GLX in `libGL.so.1` for [X11 applications](xwayland.md) |
| `libopengl0` | Desktop GL in `libOpenGL.so.0` for EGL clients |
| `mesa-dev` | Headers, linker symlinks and pkg-config files for `egl`, `glesv2`, `gl`, `glx` and `opengl` |

Upgrade the Mesa runtimes together. The EGL and GLX loaders share a private
interface with the matching Gallium build. Applications link against the
public libraries and can keep their binaries across compatible updates.
The separate `mesa-utils` package supplies `glxinfo` and `glxgears`.

The native `EGL/egltunix_render.h` header exposes [provider selection and
image exchange](render-contract.md). See [VirGL setup and testing](graphics-render-plan.md#virgl-qualification)
for accelerated QEMU guests.
Request a profile and query the current context for its supported formats,
versions and limits.

If a version manager or virtual environment takes precedence over the distro
Python, check the build interpreter with `python3 -c 'import mako, packaging, yaml'`.

### Qt 6 packages

See [Qt 6 and native QML](qt6.md) for the host tool cache, cross compilation,
native thread and socket backends, the QV4 compiler and guest checks.
`tvvt-shell` supplies the demo's default [Quickshell panel](tvvt-shell.md).
An application using Qt
Widgets can depend on the smaller Qt Base set without pulling in QML.

### Wayland packages

Install Meson, Ninja, the host Expat development headers and a host
`wayland-scanner` on PATH. The Wayland 1.26.0 cross build compiles its own
matching host scanner for core XML. Other recipes use the system scanner
for their protocols. Only the Tunix scanner goes into `libwayland-bin`.

For a build host with an older scanner, install the libxml2 development
headers and build a private host tool from the 1.26.0 source pinned in
`ports/wayland/package.json`. This avoids the 1.24 scanner's outdated
DTD warnings on newer capture protocols.

```sh
meson setup build/host-scanner /path/to/wayland-1.26.0 \
    -Dlibraries=false -Dtests=false -Ddocumentation=false
meson compile -C build/host-scanner -j32
export PATH="$PWD/build/host-scanner/src:$PATH"
```

For [X11 applications](xwayland.md), the build host also needs the X font
tools (`xfonts-utils` on Debian and Ubuntu) and `tic` (`ncurses-bin`).
The build converts bitmap fonts and prepares the server font index on the host.

GTK 3 ships a private compiled schema cache for its color, emoji and file
dialogs. Its port uses the host's `glib-compile-schemas` to prepare that cache.
GTK gives preference to schemas available in the system and user search paths.

Build `libwayland-dev` for headers, the client and server libraries, and native
developer tools. `wayland-protocols` installs the standard XML and
`tunix-wayland-protocols` supplies the TVVT shell extensions. The default
desktop includes `tunix-compositor` (`twc` and `tvvtt`), `tunix-desktop`
(`tvvt-wc`) and `tvvt-shell`. Install `weston-simple-shm` to try a software window.
`libxkbcommon0` and `xkb-data` supply seat mapping. `weston-simple-egl`
adds an accelerated example for the native Mesa Wayland platform.
See the [Wayland implementation and commands](graphics-render-plan.md#wayland-software-window-implementation).

The [desktop file services](gvfs.md) include GLib, GVfs, dconf, XDG directories,
desktop-file-utils, MIME data and Adwaita icons. Building from source needs
host `gdbus-codegen`, `glib-mkenums`, `glib-compile-schemas`, `msgfmt`,
`update-mime-database` and `gtk-update-icon-cache`. Target GIO module
declarations are checked in a running guest.

For [userspace filesystem providers](userfs.md), build against
`libfuse3-dev` with `pkg-config fuse3`. The target library uses the native
mount endpoint. The demo includes `fuse3`, `fuse-archive`, `sshfs`, the
development files and GVfs support for SFTP and POSIX paths.

The alternative `waybar` package brings in GTK 3, gtkmm, and gtk-layer-shell. A fresh source
build also needs host `gperf`, `sassc`, `msgfmt`, `glib-compile-resources`,
`glib-mkenums`, and `glib-genmarshal` on PATH. Tunix packages reuse the usual
binary cache. The GTK port enables Wayland and built-in input modules.
See [TVVT](tvvt.md#wlroots-desktop) for the panel and its configuration.

The libffi port supports native foreign calls. Allocating an executable
closure trampoline returns `ENOTSUP` until the port has a Tunix W^X allocator.
