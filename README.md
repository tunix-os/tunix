# tunix

A hobby UNIX-like OS scaffold: mostly C++, x86_64 assembly entry code, and a
mostly monolithic kernel with room for future userspace services.

The current kernel prints `Hello world from tunix (x86_64 kernel)!` to the VGA
screen and serial debug console, then halts. GRUB/Multiboot2 loads it from a raw
disk image. There is no filesystem in this scaffold.

## Build and run

On Debian/Ubuntu, the required tools are available in these packages:

```sh
sudo apt install build-essential binutils grub-common grub-pc-bin qemu-system-x86 python3
make check-tools
make -j
make disk
make run-headless
```

Exit terminal QEMU with **Ctrl-a x**. `make run` opens a VM window and keeps serial
output in the terminal. The hello message appears in both the VM window and the
serial console; `make run-headless` shows only the serial console.
`make qemu` aliases `make run`.

```sh
make help              # all shortcuts
make smoke             # boot raw disk and verify serial hello automatically
make debug             # start paused with GDB listening on localhost port 1234
gdb build/kernel/tunix.elf
# in GDB:
# target remote :1234
# break kernel_main
# continue
make clean             # remove build artifacts
```

The debug target uses QEMU's GDB endpoint; see the
[QEMU invocation reference](https://www.qemu.org/docs/master/system/qemu-manpage.html).

Native x86_64 GCC/binutils work for this initial freestanding build. To use a
cross toolchain, run `make CROSS=x86_64-elf-`. Assembly uses GNU assembler syntax,
so NASM is not needed. Settings live in `mk/config.mk` and `mk/qemu.mk`; examples:

```sh
make disk DISK_SIZE_MB=128
make run-headless QEMU_MEMORY=256M
make debug GDB_PORT=1235
```

The image is recreated when requested, so size overrides take effect. Outputs
are `build/kernel/tunix.elf` (with symbols), `build/kernel/tunix.map`, and
`build/images/tunix.img` (64 MiB by default). Bytes after the kernel are unused
space reserved for future disk contents.

## Source layout

```text
kernel/
  arch/x86_64/    Multiboot2 header, protected-to-long-mode entry, linker script
  drivers/       Working VGA text and COM1 serial consoles
  include/       Kernel interfaces
  mm/            Memory management stub
  proc/          Process and scheduler stub
  fs/            VFS stub
  sys/           Syscall stub
  ipc/           IPC stub for future services
include/tunix/   Reserved shared kernel/userspace ABI
userspace/
  init/          PID 1 stub
  libc/          libc/syscall wrapper stub
  sh/            Shell stub
  services/      Future userspace services
mk/              Build, image, and QEMU Makefile fragments
tools/           Raw disk builder and QEMU smoke check
docs/            Design and raw disk layout
build/           Generated artifacts (ignored by Git)
```

`kernel/Makefile` and `tools/Makefile` delegate to the root build.
`userspace/Makefile` is a placeholder; userspace source is not built or run yet.
See [docs/design.md](docs/design.md) for boot details and scaffold boundaries.
