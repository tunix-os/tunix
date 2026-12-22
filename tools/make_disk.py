#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Place GRUB BIOS boot code and a kernel in fixed raw disk sectors."""
import argparse
import os
from pathlib import Path
import re
import struct
import subprocess
import tempfile

SECTOR_SIZE = 512
CORE_LBA = 1
KERNEL_LBA = 2048


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--kernel", type=Path, required=True)
    parser.add_argument("--output", type=Path, required=True)
    parser.add_argument("--size-mb", type=int, default=128)
    parser.add_argument("--grub-dir", type=Path, default=Path("/usr/lib/grub/i386-pc"))
    parser.add_argument("--grub-mkimage", default="grub-mkimage")
    parser.add_argument("--log-buf-len", help="kernel log storage in bytes, optionally with K/M/G suffix")
    parser.add_argument("--diagnostic-log-buf-len", help="diagnostic transcript size with optional K/M/G")
    args = parser.parse_args()
    if args.log_buf_len and not re.fullmatch(r"[0-9]+[KkMmGg]?", args.log_buf_len):
        parser.error("invalid log buffer size")
    boot_args = f" log_buf_len={args.log_buf_len}" if args.log_buf_len else ""
    if args.diagnostic_log_buf_len:
        if not re.fullmatch(r"[0-9]+[KkMmGg]?", args.diagnostic_log_buf_len):
            parser.error("invalid diagnostic transcript size")
        boot_args += f" diagnostic_log_buf_len={args.diagnostic_log_buf_len}"

    # Size the fixed-sector blocklist from the ELF bytes before invoking GRUB.
    # No filesystem metadata or host block-device operations are involved.
    kernel = args.kernel.read_bytes()
    kernel_sectors = (len(kernel) + SECTOR_SIZE - 1) // SECTOR_SIZE
    disk_size = args.size_mb * 1024 * 1024
    end = (KERNEL_LBA + kernel_sectors) * SECTOR_SIZE
    if not kernel.startswith(b"\x7fELF"):
        parser.error("kernel must be an ELF image")
    if disk_size < end:
        parser.error("disk is too small for the kernel at LBA 2048")
    if args.output.is_symlink() or (args.output.exists() and not args.output.is_file()):
        parser.error("output must be a regular file")
    if args.output.resolve() == args.kernel.resolve():
        parser.error("output cannot overwrite the kernel")
    boot = bytearray((args.grub_dir / "boot.img").read_bytes())
    if len(boot) != SECTOR_SIZE or boot[510:] != b"\x55\xaa":
        parser.error("unexpected GRUB BIOS boot.img format")
    args.output.parent.mkdir(parents=True, exist_ok=True)

    with tempfile.TemporaryDirectory(prefix="tunix-disk-", dir=args.output.parent) as work:
        work = Path(work)
        config = work / "grub.cfg"

        # GRUB's (hd0) sector blocklist locates the kernel without a filesystem.
        # Keep its sector count synchronized with the emitted image bytes.
        # Override the optional RGB header preference after multiboot2 loads it.
        config.write_text(
            f"multiboot2 (hd0){KERNEL_LBA}+{kernel_sectors}{boot_args}\nset gfxpayload=text\nboot\n",
            encoding="ascii",
        )
        core_path = work / "core.img"
        subprocess.run([
            args.grub_mkimage, "-d", str(args.grub_dir), "-O", "i386-pc",
            "-p", "", "-c", str(config), "-o", str(core_path), "biosdisk", "multiboot2",
        ], check=True)
        core = bytearray(core_path.read_bytes())
        core_sectors = (len(core) + SECTOR_SIZE - 1) // SECTOR_SIZE
        if core_sectors < 2 or CORE_LBA + core_sectors > KERNEL_LBA:
            parser.error("GRUB core does not fit before the kernel")

        # GRUB's i386-pc BIOS layout: boot.h, offsets.h, and util/setup.c.
        # boot.img loads core's first sector; diskboot then loads the remainder.
        struct.pack_into("<Q", boot, 0x5c, CORE_LBA)
        boot[0x64] = 0xff              # preserve BIOS-supplied boot drive
        boot[446:510] = bytes(64)      # no partition table or filesystem
        struct.pack_into("<QHH", core, 500, CORE_LBA + 1, core_sectors - 1, 0x820)
        core[488:500] = bytes(12)      # terminate the backwards blocklist

        image = work / "disk.img"
        with image.open("wb") as disk:
            disk.truncate(disk_size)
            disk.write(boot)
            disk.seek(CORE_LBA * SECTOR_SIZE)
            disk.write(core)
            disk.seek(KERNEL_LBA * SECTOR_SIZE)
            disk.write(kernel)

        # Publish only a completely assembled image. The temporary file is on the
        # same filesystem as the destination, so replacement is atomic.
        os.replace(image, args.output)
    print(f"{args.output}: {args.size_mb} MiB; GRUB LBA 1+{core_sectors}; "
          f"kernel LBA {KERNEL_LBA}+{kernel_sectors}; unused from LBA {KERNEL_LBA + kernel_sectors}")


if __name__ == "__main__":
    main()
