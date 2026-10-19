#!/usr/bin/env python3
"""Build a removable EFI GRUB disk without mounting or touching host disks."""
import argparse
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--grub-dir', default='/usr/lib/grub/x86_64-efi')
    parser.add_argument('--grub-mkstandalone', default='grub-mkstandalone')
    args = parser.parse_args()
    if not args.kernel.read_bytes().startswith(b'\x7fELF'):
        parser.error('kernel must be an ELF')
    if args.output.is_symlink() or (args.output.exists() and not args.output.is_file()):
        parser.error('output must be a regular file')
    if args.output.resolve() == args.kernel.resolve():
        parser.error('output cannot replace the kernel')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='tunix-efi-', dir=args.output.parent) as directory:
        work = Path(directory).resolve()
        root = work / 'esp'
        loader = root / 'EFI/BOOT/BOOTX64.EFI'
        loader.parent.mkdir(parents=True)
        config = work / 'grub.cfg'
        config.write_text('insmod all_video\n'
                          'multiboot2 (memdisk)/boot/tunix.elf\n'
                          'set gfxpayload=800x600x32,auto\nboot\n')
        subprocess.run([args.grub_mkstandalone, '-O', 'x86_64-efi', '-d', args.grub_dir,
                        '--locales=', '--fonts=', '--modules=multiboot2 all_video',
                        '-o', str(loader), f'boot/grub/grub.cfg={config}',
                        f'boot/tunix.elf={args.kernel.resolve()}'], check=True)
        partition = work / 'esp.img'
        partition_bytes = 64 << 20
        with partition.open('wb') as file:
            file.truncate(partition_bytes)
        subprocess.run(['mkfs.fat', '-F', '32', '-n', 'TUNIXEFI', str(partition)], check=True)
        subprocess.run(['mmd', '-i', str(partition), '::/EFI', '::/EFI/BOOT'], check=True)
        subprocess.run(['mcopy', '-i', str(partition), str(loader),
                        '::/EFI/BOOT/BOOTX64.EFI'], check=True)
        # An MBR EFI System Partition is sufficient; no legacy boot code or
        # host grub-install invocation is involved. The BIOS image is separate.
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
    print(f'{args.output}: FAT32 EFI System Partition with GRUB BOOTX64.EFI')


if __name__ == '__main__':
    main()
