# Initial design

tunix starts as a mostly monolithic, UNIX-like kernel written in freestanding
C++20 with GNU assembler `.S` files for x86-specific entry code. Keep process,
memory, filesystem, syscall, and IPC work in their respective kernel directories.
The userspace tree reserves init, libc, a shell, and services for the eventual
hybrid design. These components are comment-only stubs and are not functional.

The implemented milestone is deliberately small: BIOS boots GRUB, GRUB loads
kernel ELF bytes from raw disk sectors using Multiboot2, assembly sets up long
mode, and C++ prints to VGA text memory and COM1 before halting. There is no filesystem, disk driver,
scheduler, userspace execution, or syscall implementation.

The bootstrap loads at physical 1 MiB, identity-maps the first 1 GiB using 2 MiB
pages, installs a minimal GDT and a 16 KiB stack, and calls `kernel_main` using
the x86_64 System V calling convention. Interrupts remain disabled. The paging
setup is an initial mapping, not a virtual memory manager. It has no page-level
protection separation yet. SSE/MMX and the red zone are disabled in the build.

Until runtime support is added, avoid exceptions, RTTI, heap allocation, global
constructors, and code requiring standard library or compiler runtime helpers.
The build links directly with `ld` and uses no host libc or libstdc++.

The console writes each message to both the 80-by-25 VGA text screen at physical
address `0xb8000` and the COM1 debug port. The VGA console clears the screen at
initialization and supports newlines, carriage returns, wrapping, and scrolling.
The Multiboot2 header declares EGA text support and requires a console using its
[console flags tag](https://www.gnu.org/software/grub/manual/multiboot2/html_node/Console-header-tags.html).
The BIOS/GRUB boot path supplies text mode; the kernel writes its mapped video
memory directly from long mode.

## Raw disk layout

All sectors are 512 bytes. There is no partition table or filesystem.

| Location | Contents |
| --- | --- |
| LBA 0 | GRUB BIOS `boot.img`, patched to find the core at LBA 1 |
| LBA 1 onward | GRUB `core.img`, with biosdisk and multiboot2 modules |
| LBA 2048 onward | Kernel ELF bytes, padded implicitly to whole sectors |
| After kernel | Unused zero-filled space for later disk-layout work |

The builder embeds `multiboot2 (hd0)2048+COUNT` followed by `boot` in GRUB's core.
The kernel stays an ELF image so GRUB can load its segments and zero its BSS;
it is stored directly on disk without a file container. `grub-mkimage` generates
the core; the builder patches the BIOS boot-sector pointer and diskboot blocklist
using GRUB's i386-pc format. No mount, loop device, root privilege, or installation
to a host disk is needed. The image builder reports the first unused sector.

The blocklist assumes QEMU exposes the image as the first BIOS disk, as the Make
targets do. Moving the kernel requires regenerating the image. The unused space
has no root filesystem yet; adding one will require a disk layout and driver.

References: [GRUB blocklist syntax](https://www.gnu.org/software/grub/manual/grub/html_node/Block-list-syntax.html),
[Multiboot2 specification](https://www.gnu.org/software/grub/manual/multiboot2/multiboot.html),
and GRUB's [BIOS boot offsets](https://github.com/rhboot/grub2/blob/master/include/grub/i386/pc/boot.h),
[core offsets](https://github.com/rhboot/grub2/blob/master/include/grub/offsets.h),
and [installer implementation](https://github.com/rhboot/grub2/blob/master/util/setup.c).
