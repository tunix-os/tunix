# Userland profiles and roadmap {#userland_waves}

The demo disk includes the native ports below. The embedded recovery image keeps its own BusyBox tools. [Ports and SDK](ports.md) describes how to build from source. [tpkg](tpkg.md) describes binary packages and installation.

| Wave | User-facing result |
| --- | --- |
| 1–3 | [SDK](ports.md), [GNU coreutils](coreutils-port.md), [archive and text tools](archive-tools.md) |
| 4–5 | [Terminal libraries and zsh](terminal-userland.md), [Vim](vim-port.md) |
| 6 | [OpenSSL, certificate trust, curl and wget](https-ports.md) |
| 6.5 | Local accounts and authenticated console sessions |
| 7 | Upstream less, GNU ed and selected util-linux tools |
| 8 | @subpage native_toolchain_plan "Self-hosting GNU C and C++ toolchain" |
| 9 | CMake/CTest, htop, FAT32 and ext2 tools, x86-64 UEFI GRUB |
| 10 | System identification, device names, kernel log display and memory reporting |

## Wave 6.5: local accounts and login

Fresh normal images provision an administrator and lock direct root login. Demo prompts for root with an empty password. Existing installations keep their accounts. For the four virtual terminals, account switching and the limits of PAM-like policy, see [accounts and console logins](multi-user.md).

## Wave 7: pager, editor and scoped storage

Use ordinary VFS permissions to edit a disk-image file. To edit a native disk, libfdisk stages a proposed table and submits one validated commit using a descriptor from `storage-srv`. Authentication runs through `user-srv`. Data I/O remains in kernel VFS/cache/block code.

See [pager, editor and disk utilities](wave7-tools.md) for the port and disposable BIOS/UEFI tests. [Scoped storage authority](storage-capabilities.md) defines grants, session lifetime and what a tool may retry.

## Wave 9 — native development and installation tools

The demo ext4 root ships CMake 4.5.0, htop 3.5.3, dosfstools 4.2,
e2fsprogs 1.47.4 and GRUB 2.14. Development tools and htop are in
`/usr/bin`. Filesystem administration tools and `grub-install` are in
`/usr/sbin`. To keep the exact package set for a future build, run
`make -j32 demo-prebuilts`. Use `make -j32 demo-offline` to boot a fresh
root from that saved package lock.

| Stage | Demo component | Qualification |
| --- | --- | --- |
| 9.1 | Prebuilt demo lock and package objects outside the build tree | `make demo-prebuilts` exports the current selection. `make demo-offline` replays it. |
| 9.2 | htop using native process and system observations | `make test-htop` drives the interactive UI through a PTY. |
| 9.3 | CMake and CTest with the Unix Makefiles generator | `make test-cmake` rebuilds CMake with native GCC/G++ and runs a mixed-language project. |
| 9.4 | dosfstools with a partition-relative storage descriptor | `make test-dosfstools` runs the upstream cases and checks a mounted file on 512-byte and 4-KiB NVMe namespaces. |
| 9.5 | Ext2 format, inspection, labeling and repair | `make test-e2fsprogs` checks repair statuses, ACLs, directory indexing and interoperability with host e2fsprogs. |
| 9.6 | GRUB utilities and x86-64 EFI modules | `make test-grub-install` prepares a second disk inside Tunix, detaches the source, resets OVMF variables and boots the new installation. |

The filesystem tools take ordinary image paths or partition targets named `tunix:diskNpM` or `tunix:<filesystem-uuid>`.
Disk selectors require the calling session's storage-srv capability. Format
and repair use an exclusive partition writer. The host checks both GPT copies,
filesystem consistency and persisted content on disposable images.
See [FAT32](fat32.md), [ext2](ext2.md), [ext4](ext4.md) and [storage authority](storage-capabilities.md).

### Building CMake projects

The demo package supplies CMake 4.5.0, CTest and their matching modules. On
Tunix, use `cmake -S . -B build -G 'Unix Makefiles'`, then `cmake --build
build -j 24` on the 24-vCPU development guest. CMake detects the native GCC
and G++ and can execute configure probes. The host SDK supplies
`cmake/tunix-toolchain.cmake` for cross builds.

It finds target headers and
libraries in the SDK and finds build tools on the host. C++ ports select a
matched Tunix cross GCC/G++ pair with `TUNIX_CROSS_CC` and `TUNIX_CROSS_CXX`.
Use `make -j32 test-cmake` for the native compiler, mixed C/C++ project and
CMake self-build qualification. The demo uses the packaged binary.

### Native UEFI installation

The GRUB package supplies Tunix executables and matching x86-64 EFI modules.
For an installed ext4 or ext2 tree mounted at `/mnt/install`, place the matching
Multiboot2 kernel at `/mnt/install/boot/tunix.elf` and mount its FAT32 ESP at
`/mnt/install/boot/efi`. The following commands run inside Tunix.

```sh
export PATH=/usr/sbin:/usr/bin:/sbin:/bin
mkdir -p /mnt/install/boot/grub
grub-probe --target=device /mnt/install/boot
grub-probe --target=device /mnt/install/boot/efi
grub-mkconfig --root-directory=/mnt/install -o /mnt/install/boot/grub/grub.cfg
grub-install --target=x86_64-efi --removable --no-nvram \
  --efi-directory=/mnt/install/boot/efi --boot-directory=/mnt/install/boot \
  --fonts= --locales=
```

`test-grub-install` uses the new root image format. Pass `ROOT_FS=ext2` for
the legacy fixture. GRUB names its reader `ext2` for both formats.

The removable loader goes to `EFI/BOOT/BOOTX64.EFI`. Mount discovery uses the
caller's namespace, and GRUB reads the filesystem UUID through a scoped
partition descriptor. EFI installation writes ordinary files on the mounted
volumes. The installed kernel must select its intended root device and
partition in its boot profile.

## Wave 10 — system tools and observation

| Tool | What the user sees |
| --- | --- |
| `dmesg -H` | Calendar minutes and relative times, with a pager for terminal snapshots. `-P` bypasses the pager. Follow streams directly and recordings keep monotonic timestamps. See [kernel log](kernel-log.md). |
| `uname -r`, bundled `-srv` and `-drv` binaries with `--version` | The same build version as the kernel boot banner. `make tunix-version` prints the build selection. |
| `lspci` | Vendor, device and class names from `/usr/share/pci.ids`. Use `-n` for numbers, `-nn` for both, `-D` for domains, `-s` or `-d` to select by slot or ID, `-i` for another database and `-v` for capabilities. JSON retains numeric IDs. |
| `htop` | Terminal function keys F1–F12 and separate used and file-cache memory from the [system observation API](process-observation.md#system-statistics). |

Development builds use `0.0.1-<short-commit>` (or `0.0.1-unknown` without Git). `TUNIX_RELEASE=1` selects `0.0.1`. The suffix identifies the checkout. Executable hashes and signatures also reflect uncommitted build inputs. Third-party drivers can use independent versions and must build against the target kernel/service SDK.

The [bundled PCI ID database](../data/pci/pci.ids) comes from [pciutils/pciids revision 7b231cf](https://github.com/pciutils/pciids/tree/7b231cfd76ccfeb2d465575bb95993bbfbc291a7). Preserve its license header on update.

`make -j32 test-htop` checks the disk-root commands, file-cache growth and F2/F10 delivery through QEMU's emulated keyboard, alongside the PTY test.
