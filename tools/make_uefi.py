#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Build a removable EFI GRUB disk without mounting or touching host disks."""
import argparse
import os
import re
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--esp-only', action='store_true', help='emit the FAT32 volume for GPT assembly')
    parser.add_argument('--efi-output', type=Path,
                        help='also retain the standalone loader for an existing GRUB/ESP')
    parser.add_argument('--virtio-gpu', action='store_true', help='request native Q35 virtio display handoff')
    parser.add_argument('--root-source', default='', help='optional Tunix root= selector')
    parser.add_argument('--log-buf-len', help='kernel log storage in bytes, optionally with K/M/G suffix')
    parser.add_argument('--diagnostic-log-buf-len', help='diagnostic transcript size with optional K/M/G')
    parser.add_argument('--diagnostic', action='store_true',
                        help='show a framebuffer handoff notice before entering the kernel')
    parser.add_argument('--grub-font', type=Path, default=Path('/usr/share/grub/unicode.pf2'))
    parser.add_argument('--grub-dir', default='/usr/lib/grub/x86_64-efi')
    parser.add_argument('--grub-mkstandalone', default='grub-mkstandalone')
    parser.add_argument('--gfxpayload', default='1920x1080x32,1280x720x32,800x600x32,auto')
    args = parser.parse_args()
    if not all(re.fullmatch(r'auto|[1-9][0-9]*x[1-9][0-9]*(?:x(?:24|32))?', mode)
               for mode in args.gfxpayload.split(',')):
        parser.error('invalid GRUB graphics mode list')
    if args.root_source and not re.fullmatch(r'[A-Za-z0-9:=._-]+', args.root_source):
        parser.error('invalid Tunix root selector')
    if args.log_buf_len and not re.fullmatch(r'[0-9]+[KkMmGg]?', args.log_buf_len):
        parser.error('invalid log buffer size')
    boot_args = f' root={args.root_source}' if args.root_source else ''
    if args.virtio_gpu:
        boot_args += ' virtio_gpu=1'
    if args.log_buf_len:
        boot_args += f' log_buf_len={args.log_buf_len}'
    if args.diagnostic_log_buf_len:
        if not re.fullmatch(r'[0-9]+[KkMmGg]?', args.diagnostic_log_buf_len):
            parser.error('invalid diagnostic transcript size')
        boot_args += f' diagnostic_log_buf_len={args.diagnostic_log_buf_len}'
    if not args.kernel.read_bytes().startswith(b'\x7fELF'):
        parser.error('kernel must be an ELF')
    outputs = [args.output] + ([args.efi_output] if args.efi_output else [])
    resolved = {args.kernel.resolve()}
    for output in outputs:
        if output.is_symlink() or (output.exists() and not output.is_file()):
            parser.error('outputs must be regular files')
        if output.resolve() in resolved:
            parser.error('outputs must differ from the kernel and each other')
        resolved.add(output.resolve())
        output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='tunix-efi-', dir=args.output.parent) as directory:
        work = Path(directory).resolve()
        root = work / 'esp'
        loader = root / 'EFI/BOOT/BOOTX64.EFI'
        loader.parent.mkdir(parents=True)
        config = work / 'grub.cfg'
        extra_files = []
        if args.diagnostic:
            # Keep gfxpayload in the same mode as the visible loader notice.
            # No UART is needed to identify a stall before kernel GOP mapping.
            if not args.grub_font.is_file():
                parser.error('diagnostic gfxterm requires --grub-font')
            extra_files = [f'boot/tunix-font.pf2={args.grub_font.resolve()}']
            config.write_text('insmod all_video\n'
                              'loadfont (memdisk)/boot/tunix-font.pf2\n'
                              'set gfxmode=800x600x32,auto\nset gfxpayload=keep\n'
                              'terminal_output gfxterm\n'
                              'echo "Tunix diagnostic: GRUB loading embedded kernel"\n'
                              f'multiboot2 (memdisk)/boot/tunix.elf{boot_args}\n'
                              'echo "Tunix diagnostic: entering kernel; waiting for framebuffer"\n'
                              'sleep 2\nboot\n')
        else:
            config.write_text('insmod all_video\n'
                              f'multiboot2 (memdisk)/boot/tunix.elf{boot_args}\n'
                              f'set gfxpayload={args.gfxpayload}\nboot\n')
        subprocess.run([args.grub_mkstandalone, '-O', 'x86_64-efi', '-d', args.grub_dir,
                        '--locales=', '--fonts=', '--modules=multiboot2 all_video',
                        '-o', str(loader), f'boot/grub/grub.cfg={config}',
                        f'boot/tunix.elf={args.kernel.resolve()}', *extra_files], check=True)
        partition = work / 'esp.img'
        # The GRUB standalone file embeds the complete kernel/recovery payload.
        # Grow in 16-MiB steps, retaining room for FAT metadata and future edits;
        # a fixed 64-MiB ESP no longer fits the expanded signed service set.
        unit = 16 << 20
        partition_bytes = max(64 << 20, (loader.stat().st_size + unit + unit - 1) // unit * unit)
        with partition.open('wb') as file:
            file.truncate(partition_bytes)
        subprocess.run(['mkfs.fat', '-F', '32', '-n', 'TUNIXEFI', str(partition)], check=True)
        subprocess.run(['mmd', '-i', str(partition), '::/EFI', '::/EFI/BOOT'], check=True)
        subprocess.run(['mcopy', '-i', str(partition), str(loader),
                        '::/EFI/BOOT/BOOTX64.EFI'], check=True)
        image = partition
        if not args.esp_only:
            # The separate UEFI boot disk needs only an MBR ESP.
            first_lba = 2048
            mbr = bytearray(512)
            struct.pack_into('<B3sB3sII', mbr, 446, 0, b'\xfe\xff\xff', 0xef,
                             b'\xfe\xff\xff', first_lba, partition_bytes // 512)
            mbr[510:] = b'\x55\xaa'
            image = work / 'uefi.img'
            with image.open('wb') as disk, partition.open('rb') as source:
                disk.write(mbr)
                disk.seek(first_lba * 512)
                shutil.copyfileobj(source, disk)
        os.replace(image, args.output)
        if args.efi_output:
            # Publish a complete loader even when its destination is on another
            # filesystem. No host ESP, boot menu or NVRAM setting is modified.
            with tempfile.NamedTemporaryFile(dir=args.efi_output.parent,
                                             prefix='.tunix-efi-', delete=False) as file:
                staged = Path(file.name)
                try:
                    with loader.open('rb') as source:
                        shutil.copyfileobj(source, file)
                except BaseException:
                    staged.unlink()
                    raise
            try:
                os.replace(staged, args.efi_output)
            finally:
                staged.unlink(missing_ok=True)
    print(f'{args.output}: FAT32 EFI System Partition with GRUB BOOTX64.EFI')
    if args.efi_output:
        print(f'{args.efi_output}: standalone GRUB with embedded tunix kernel')


if __name__ == '__main__':
    main()
