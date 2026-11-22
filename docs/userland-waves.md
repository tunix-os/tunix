# Userland profiles and roadmap {#userland_waves}

Userland sequence, following the completed ports/SDK, core utilities,
archive/text tools, terminal libraries/zsh and Vim waves. The implementation contracts live in the linked subsystem guides.

| Wave | Scope |
| --- | --- |
| 6 | [Implemented TLS/HTTPS ports](https-ports.md): OpenSSL, certificate trust, curl/libcurl and GNU wget |
| 6.5 | Local users/groups, authentication, login sessions and account-switching policy |
| 7 | Selected util-linux libraries/tools including fdisk/cfdisk, upstream less and GNU ed |
| 8 | @subpage native_toolchain_plan "Self-hosting GNU C and C++ toolchain" |
| 9 | Native CMake/CTest, htop, FAT32 and ext2 utilities, and GRUB for x86-64 UEFI |

Keep Tunix's native mount/umount/df and hardware queries where their interfaces
already meet the need. New ports use the existing pinned-source SDK workflow.

## Wave 6.5: local accounts and login

[Accounts and console logins](multi-user.md) records the implementation,
provisioning policy, private canonical database, authentication/admission
boundaries, native tools and four VTs. Existing installations keep their
accounts; fresh normal images create a regular administrator and locked root,
while demo prompts for login with a blank root password. BusyBox recovery stays independent.

The same user-srv owns future PAM-like adapters and account-switching policy.
Privileged `su`/`sudo` execution/frontends follow the qualified login path; full
PAM/module ABI, sudoers grammar and directory accounts are not implemented.
Those extensions must bind exact executable/argv/environment, caller incarnation,
namespace/confinement and terminal-child lifecycle, rather than treating a
successful password check as transferable credential authority.

## Wave 7: pager, editor and scoped storage

The [pager/editor/utility profile](wave7-tools.md) supplies upstream less, GNU ed
and selected util-linux libraries and tools. Image-file partition editing uses
ordinary VFS permissions. [Native storage authority](storage-capabilities.md)
separates bounded probing, scoped raw content IO and validated table commits,
using the existing FD capability/transfer machinery. Mount namespace authority
remains independent.

Init enrolls explicit grants into the signed storage-srv, which obtains
requester-bound administrator decisions from user-srv. Tools receive attenuated
kernel descriptors; data IO stays in kernel VFS/cache/block code. The libfdisk
adapter stages table writes privately and explicitly commits once. Interactive
planning takes no exclusive whole-medium lease. No ambient raw device nodes,
client-reported authentication results or per-read service proxy are involved.

Demo installs the ports under /usr and retains the independent BusyBox embedded
root. BIOS/UEFI disposable-disk fixtures exercise image tools and native
AHCI/NVMe administration, permissions, authentication, replacement and persistent
bytes. Physical media qualification remains separate.

Use pinned archives and small patches first; substantial adaptations can move to
maintained forks. Native CPU/CET/IFUNC policy and the Make jobserver remain intact.
All 9950X builds use -j32. Native N100 qualification remains deferred until requested.

## Wave 9 — native development and installation tools

The demo ext2 root ships CMake 4.5.0, htop 3.5.3, dosfstools 4.2,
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
See [FAT32](fat32.md), [ext2](ext2.md) and [storage authority](storage-capabilities.md).

### Building CMake projects

The demo package supplies CMake 4.5.0, CTest and their matching modules. On
Tunix, use `cmake -S . -B build -G 'Unix Makefiles'`, then `cmake --build
build -j 24` on the 24-vCPU development guest. CMake detects the native GCC
and G++ and can execute configure probes. The host SDK supplies
`cmake/tunix-toolchain.cmake` for cross builds. It finds target headers and
libraries in the SDK and finds build tools on the host. C++ ports select a
matched Tunix cross GCC/G++ pair with `TUNIX_CROSS_CC` and `TUNIX_CROSS_CXX`.
Use `make -j32 test-cmake` for the native compiler, mixed C/C++ project and
CMake self-build qualification. The demo uses the packaged binary.

### Native UEFI installation

The GRUB package supplies Tunix executables and matching x86-64 EFI modules.
For an installed ext2 tree mounted at `/mnt/install`, place the matching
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

The removable loader goes to `EFI/BOOT/BOOTX64.EFI`. Mount discovery uses the
caller's namespace, and GRUB reads the filesystem UUID through a scoped
partition descriptor. EFI installation writes ordinary files on the mounted
volumes. The installed kernel must select its intended root device and
partition in its boot profile.

## Wave 10 — system tools and observation

- `dmesg -H` groups native log records by calendar minute with relative
  timestamps and pages terminal snapshots. Use `-P` to bypass the pager.
  Follow mode streams directly and the recording format remains monotonic.
  See [Kernel log](kernel-log.md).
- Development images report `0.0.1-<short-commit>` in the boot banner,
  `uname -r` and each bundled service and driver's `--version` output.
  `make tunix-version` prints the selected string. Release builds use
  `TUNIX_RELEASE=1` to select `0.0.1`. Git-less development builds use
  `0.0.1-unknown`. The suffix identifies the checked-out commit. Local
  changes still participate in the existing executable hashes and signatures.
  Third-party drivers may version their own binaries independently. Record
  the Tunix build version and use the matching SDK headers for the target
  kernel and service APIs. Version strings are descriptive metadata.
- `lspci` resolves vendor, device and class names from `/usr/share/pci.ids`.
  Use `-n` for numbers, `-nn` for names and numbers, `-D` for PCI domains,
  `-s` for slot selection, `-d` for ID selection, `-i` for a local override
  and `-v` for the native capability summary. The existing `--json` schema
  remains numeric. The bundled [PCI ID Repository snapshot](../data/pci/pci.ids)
  is pinned to commit `7b231cfd76ccfeb2d465575bb95993bbfbc291a7` from
  [pciutils/pciids](https://github.com/pciutils/pciids). Keep its license header
  when updating the file.
- The Tunix terminfo entry and input service agree on F1 through F12.
  htop's memory meter separates file-backed cache from used pages using
  the [system observation API](process-observation.md#system-statistics).

`make -j32 test-htop` checks the disk-root commands, a file-cache growth
sample and physical F2/F10 delivery in QEMU, alongside the native PTY test.
