# Userland profiles and roadmap {#userland_waves}

Userland sequence, following the completed ports/SDK, core utilities,
archive/text tools, terminal libraries/zsh and Vim waves. The implementation contracts live in the linked subsystem guides.

| Wave | Scope |
| --- | --- |
| 6 | [Implemented TLS/HTTPS ports](https-ports.md): OpenSSL, certificate trust, curl/libcurl and GNU wget |
| 6.5 | Local users/groups, authentication, login sessions and account-switching policy |
| 7 | Selected util-linux libraries/tools including fdisk/cfdisk, upstream less and GNU ed |
| 8 (proposed) | @subpage native_toolchain_plan "Self-hosting GNU C and C++ toolchain" |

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

## Wave 9 proposal — native build, observation and installation tools

The exit test is a second virtual disk prepared entirely from a running demo.
It must boot under OVMF with the source disk detached and run a program from
its own ext2 root. Qualify the following pieces independently along the way.

1. **Prebuilt packages and demo selection.** Pin upstream release archives and
   checksums, keep small patch series with the recipes, and separate build-only
   dependencies from the installed closure. Preserve existing library and file
   ownership. Save the five ports, their runtime dependencies, and a complete
   demo lock outside the build tree. Verify hashes and replay into an empty
   staging tree using only the saved artifacts. Boot that image offline.
   Add a binary-only replay test that fails on a missing object before any
   compiler or package source build starts. Keep package refresh and the native
   GCC bootstrap explicit. On the 9950X use 32 host jobs and 24 vCPUs/jobs for
   native source builds.
2. **htop.** Implement an upstream platform backend over the same native
   process/system samples used by ps and top. Track process incarnations across
   refreshes, derive CPU percentages from monotonic counter deltas, and honor
   validity and argv visibility. Report supported fields and actions only.
   Start with the existing narrow ncurses and ASCII meters; check the selected
   release's configure options. Test resize, sorting, filtering, exit during
   refresh, CPU load, RSS and signal permission as a regular user. Compare
   refresh CPU cost with native top on the same workload.
3. **CMake.** Cross-build a native cmake and ctest with the SDK, then build
   CMake from source using Tunix GCC and GNU Make inside Tunix. Add a Tunix
   platform module, native host identification and an SDK toolchain file.
   Qualify the Unix Makefiles generator, compiler identification, pipes,
   concurrent subprocesses and timeouts early. CMake's bundled libuv has
   OS-specific sources; test its poll/process backend directly. Reuse packaged
   curl, TLS, libarchive and compression libraries where compatible. Ship the
   matching Modules tree. Test a mixed C/C++ project with a shared library,
   try_compile/try_run, parallel build, CTest, installation and an incremental
   rebuild that does no compilation.
4. **Shared storage integration and FAT32.** Factor the existing util-linux
   target/FD adapter as needed. Ordinary image paths use VFS permissions;
   tunix:diskNpM targets use storage-srv to acquire one partition-relative data
   FD with geometry and the required rights. All bulk IO stays in the kernel
   block path. A check-only request opens read-only; formatting and repair
   require an admitted writer and explicit sync. Refuse a mounted writer or a
   stale partition selection. Port dosfstools' mkfs.fat, fsck.fat and fatlabel,
   with mkfs.vfat and fsck.vfat aliases. Provide a FAT32 invocation/profile
   selecting -F 32 and Tunix-supported geometry for ESP creation. Test regular
   images and disposable partitions, including 512/4096-byte sectors, repair
   of a known inconsistency, and independent host verification. Provide xxd
   when running the upstream suite and check how many cases actually ran.
5. **e2fsprogs.** Ship mke2fs/mkfs.ext2, e2fsck/fsck.ext2, tune2fs, dumpe2fs
   and e2label. Reuse util-linux's libuuid/libblkid. Adapt libext2fs IO and
   ancillary device/mount checks to the same acquired FD. Supply an ext2-only
   mke2fs.conf and enforce the admitted feature set on explicit format/tuning
   options for Tunix targets. Test feature headers, indexed directories, ACL
   preservation, label changes, read-only diagnosis, repair exit codes,
   remount and data verification against host e2fsprogs. Include refusal of a
   live root and unsupported conversions. Keep automatic boot-time repair a
   separate policy decision.
6. **GRUB for x86-64 UEFI.** Package native utilities (including grub-probe,
   grub-mkconfig, grub-mkimage and grub-install), scripts and matching
   x86_64-efi modules. Build firmware code with GRUB's target rules and build
   user programs against Tunix libc. Implement installed-root/ESP discovery
   using mount and storage identities and add a Tunix Multiboot2 menu
   generator. Stage a matching kernel and its required boot payload. Exercise
   an explicit mounted ESP and removable installation at EFI/BOOT/BOOTX64.EFI
   with fresh OVMF variables. This path needs neither MBR code writes nor
   firmware boot-entry changes. Qualify persistent Boot####/BootOrder management
   separately if later required. The final two-disk test should create the GPT,
   format both partitions, populate a usable ext2 root, generate grub.cfg,
   install GRUB, detach the source and verify the new root identity after boot.

Upstream references include the [CMake cross-build guide](https://cmake.org/cmake/help/book/mastering-cmake/chapter/Cross%20Compiling%20With%20CMake.html),
[htop](https://github.com/htop-dev/htop), [dosfstools](https://github.com/dosfstools/dosfstools),
[e2fsprogs](https://github.com/tytso/e2fsprogs) and the [GRUB installation manual](https://www.gnu.org/software/grub/manual/grub/html_node/Installing-GRUB-using-grub_002dinstall.html).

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
