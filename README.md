# tunix

Tunix is a UNIX-like x86-64 operating system for modern desktop hardware,
written primarily in C++20. Its kernel handles processes, virtual memory, VFS,
filesystems and block I/O. Userspace services handle networking, terminal
processing and input. Selected devices run under userspace drivers with scoped
MMIO, DMA and interrupt access. Shared memory carries traffic between services.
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
  libgtk-3-dev gettext gperf sassc cmake libwayland-dev libexpat1-dev libdbus-1-dev \
  shared-mime-info gtk-update-icon-cache
git submodule update --init -- busybox qemu
make qemu-build
make check-tools
# On a fresh checkout without prebuilt compiler packages, seed them once:
# make -j"$(nproc)" gnu-packages
make -j"$(nproc)" demo
```

After exporting the demo SDK, use `make ports-plan` to see which packages
would rebuild. `make demo TPKG_BINARY_ONLY=1` refuses missing prebuilt ports.
See [package reuse and offline snapshots](docs/tpkg.md).
Use the [host Wayland scanner and Python setup](docs/ports.md#wayland-packages)
when refreshing those packages.

**Demo recreates its 16 GiB [ext4](docs/ext4.md) root on every launch**, including when
`DEMO_ROOT_IMAGE` points to another file. Log in as `root` with an empty
password at the graphical greeter. TVVT starts with the [Quickshell
panel](docs/tvvt-shell.md) and a full-screen zsh terminal behind your windows.
Click the clock to change layouts, manage removable media or open
**Appearance**. The [desktop buses](docs/desktop-bus.md) provide notifications,
tray items and media controls. Try `gio list computer:///` to view drives
through the [desktop file services](docs/gvfs.md). Press **Super+E** for
[Files](docs/file-manager.md), **Super+Space** to [search apps and files](docs/launcher.md)
or **Super+W** for the overview. Run `shutdown` in the guest
for an orderly power-off. Use `make -j32 demo ROOT_FS=ext2` to exercise the
legacy format. Changing the default leaves existing installations untouched.

Add `QEMU_VIRGL=1` for accelerated rendering on a VirGL-capable host.
For a minimalist panel, choose Waybar under **Appearance → Desktop → Panel
at next login** or start the demo with `DEMO_PANEL=waybar`.

Use `make -j"$(nproc)" demo DEMO_LOGIN_POLICY=demo` for a text login or
`DEMO_LOGIN_POLICY=graphical` to try first-administrator setup at the graphical
greeter. That account can run [`sudo -i`](docs/account-exec.md) with its own
password. See the [TVVT desktop guide](docs/tvvt.md).

- **Display.** The VM prefers 1920×1080. Use `displayctl list` to inspect modes
  and `displayctl set 1280x720` as root to resize the console and GTK window.
  For two monitors, run `make -j"$(nproc)" demo QEMU_GPU_OUTPUTS=1920x1080,1280x800`.
  Click the viewer to capture the mouse. **Super+Shift+Arrow** moves a window
  between monitors.
- **Doom.** Play the bundled Freedoom campaign from the TVVT terminal:

  ```sh
  chocolate-doom -iwad /usr/share/games/doom/freedoom1.wad
  ```
- **Network.** Demo uses QEMU NAT and DHCP. After creating a regular account
  with `useradd -m alice` and `passwd alice`, connect from the host with
  `ssh -p 2222 alice@127.0.0.1`. See the [SSH guide](docs/openssh.md).
- **Persistent disk.** Use `make run ROOT_DISK=1 ROOT_IMAGE=/path/to/root.img`
  with a prepared image. See [writable roots](docs/writable-filesystems.md).
- **Live USB.** Run `make live-usb` for a standalone UEFI image with a writable
  root on the stick. The [live USB instructions](docs/development.md#live-usb)
  cover image location, login policy and resizing the filesystem before boot.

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
