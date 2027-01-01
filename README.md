# tunix

Tunix is a UNIX-like x86-64 operating system for modern desktop hardware,
written primarily in C++20. Its kernel handles processes, virtual memory, VFS,
filesystems and block I/O. Userspace services handle networking, terminal
processing, input, display and audio. Userspace drivers run with scoped MMIO,
DMA and interrupt access. Shared memory carries traffic between services.
See the [architecture overview](docs/architecture-overview.md) and
[project priorities](docs/design.md#project-priorities).

## Build and run

Use a Linux x86-64 host with accessible KVM and the required Zen 3 / Tiger Lake
baseline features exposed to guests, including CET shadow stacks. The VM uses
the project's pinned QEMU fork for native wait instructions and IOMMU support.

On Debian or Ubuntu, install the host build and image tools:

```sh
sudo apt install build-essential libssl-dev binutils openssl grub-common grub-pc-bin \
  grub-efi-amd64-bin ovmf dosfstools mtools e2fsprogs python3 python3-venv \
  python3-mako python3-packaging python3-yaml meson ninja-build bison flex \
  curl xz-utils zstd lzip texinfo pkg-config libglib2.0-dev libpixman-1-dev \
  libgtk-3-dev libpulse-dev libpipewire-0.3-dev gettext gperf sassc cmake libwayland-dev libexpat1-dev libdbus-1-dev \
  shared-mime-info gtk-update-icon-cache xfonts-utils ncurses-bin
git submodule update --init -- busybox qemu
make qemu-build
make check-tools
# On a fresh checkout without prebuilt compiler packages, seed them once:
# make -j"$(nproc)" gnu-packages
# make -j"$(nproc)" rust-deps
# make -j"$(nproc)" rust-packages
# With clang-22 and clang++-22 on the host, prepare Clang 23 as well.
# make -j"$(nproc)" llvm
make -j"$(nproc)" demo
```

After exporting the demo SDK, use `make ports-plan` to see which packages
would rebuild. `make demo TPKG_BINARY_ONLY=1` refuses missing prebuilt ports.
Demo and live USB include [GCC, Clang, LLD and LLVM](docs/native-toolchain.md), Rust, Cargo and ripgrep.
The image builder reuses the saved GCC and Rust products. LLVM can build
from source on a cache miss unless binary-only mode is enabled. See
[Rust bootstrap prerequisites](docs/rust.md) and
[package reuse and offline snapshots](docs/tpkg.md).
Use the [host Wayland scanner and Python setup](docs/ports.md#wayland-packages)
when refreshing those packages.

**Demo recreates its 16 GiB [ext4](docs/ext4.md) root on every launch**, including when
`DEMO_ROOT_IMAGE` points to another file. Log in as `root` with an empty
password at the graphical greeter. TVVT starts with the [Quickshell
panel](docs/tvvt-shell.md) and a full-screen zsh terminal behind your windows.
Run `man tunix` for a task index or try `man ip`, `man devctl` and
`man workload` for native command examples.

| Task | How |
| --- | --- |
| Open a terminal, [Files](docs/file-manager.md) or the [launcher](docs/launcher.md) | **Super+Enter**, **Super+E** or **Super+Space** |
| Try an [X11 application](docs/xwayland.md) | Run `xterm`, `xclock` or `glxgears`. TVVT starts Xwayland on demand. Check the renderer with `glxinfo -B`. |
| Set volume, choose a sound device or review microphone access | Open **TVVT Settings → Sound**. See [Audio](docs/audio.md) for terminal commands and QEMU options. |
| Change themes, fonts and shortcuts | Open **TVVT Settings** from the clock menu or run `tvvt-settings`. |
| Manage accounts and time | Open **User Management** or **Date & Time** and unlock that page. See [administrator setup](docs/multi-user.md#add-a-desktop-administrator). |
| Connect over SSH | Create a regular user with `useradd -m alice` and `passwd alice`. On the host use `ssh -p 2222 alice@127.0.0.1`. See [SSH](docs/openssh.md). |
| Play Freedoom | `chocolate-doom -iwad /usr/share/games/doom/freedoom1.wad` |
| Play [SuperTuxKart 1.5](docs/ports.md#supertuxkart-15) | Start `make demo SUPERTUXKART=1`, then choose **SuperTuxKart** in the launcher or run `supertuxkart`. Requires a VirGL-enabled QEMU build. |
| Browse the web | Build the optional [Firefox ESR port](docs/firefox.md), start `make demo FIREFOX=1 DEMO_LOGIN_POLICY=graphical` and launch `firefox` as a regular desktop user. |
| Power off | Run `shutdown` inside the guest. |

## Choose a boot profile

Append these settings to `make -j"$(nproc)" demo`. They apply to the fresh
demo image. See [TVVT](docs/tvvt.md) for session and panel options.

| Goal | Setting |
| --- | --- |
| Text login | `DEMO_LOGIN_POLICY=demo` |
| Provision the first administrator instead of using the demo password | `DEMO_LOGIN_POLICY=graphical` |
| Two displays | `QEMU_GPU_OUTPUTS=1920x1080,1280x800` |
| [Accelerated OpenGL and WebGL](docs/graphics-render-plan.md#virgl-qualification) | Build QEMU with `QEMU_VIRGL=1`, then pass it to `make demo` as well |
| Legacy filesystem testing | `ROOT_FS=ext2` |

To retain files across boots, use `make run ROOT_DISK=1 ROOT_IMAGE=/path/to/root.img`
with a [prepared disk](docs/writable-filesystems.md). For removable media,
see [building and resizing a live USB](docs/development.md#live-usb).
Use the separate [survey USB](docs/hardware-survey-usb.md) to diagnose
firmware and device discovery.

## Development

| Task | Starting point |
| --- | --- |
| Boot the smaller embedded BusyBox system | `make run` (BIOS) or `make run-uefi` |
| Run host tests or find subsystem targets | `make test`, `make help`, [development guide](docs/development.md) |
| Build or install native packages | [Ports and SDK](docs/ports.md), [tpkg and driver packages](docs/tpkg.md) |
| Launch and measure application workers | [Confinement](docs/confinement.md), [resource controls](docs/workload-resources.md), [multiprocess benchmark](docs/platform-qualification.md) |
| Develop a service or driver | [Native services](docs/native-services.md), [device contracts](docs/device-contract.md), [service identity](docs/service-identity.md) |
| Investigate a physical system | [Hardware discovery](docs/hardware-discovery.md), [survey USB](docs/hardware-survey-usb.md) |
| Tune or benchmark a build | [LTO controls](docs/build-lto.md), [runtime tuning](docs/runtime-tuning.md), [application benchmarks](docs/app-benchmarks.md) |

The [developer guide](docs/index.md) organizes the subsystem documentation.
Run `make docs` with Doxygen installed to generate the guides, API reference
and source browser at `build/docs/html/index.html`.

## License

Tunix's original code is licensed under the GNU General Public License, version 2
or (at your option) any later version (`GPL-2.0-or-later`). See [LICENSE](LICENSE).
This grant excludes third-party components, which retain their own licenses and
notices, including submodules and vendored code. Incorporating GPLv2-only code
requires distributing the resulting combined work under GPLv2; it does not
relicense that code as GPLv2-or-later.
