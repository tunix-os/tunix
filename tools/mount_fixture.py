# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Disposable same-medium ext/FAT mount fixture; regular files only."""
import struct
import uuid
import subprocess
from pathlib import Path


def prepare(image, work, root_fs, checker=False):
    """Append a FAT32 volume. The checker fixture also sets up ext2 and a test fstab."""
    image, work = Path(image), Path(work)
    fat = work / 'mount-fat.raw'
    with fat.open('wb') as output:
        output.truncate(64 << 20)
    subprocess.run(['mkfs.fat', '-F', '32', '-n', 'MOUNTFAT', str(fat)], check=True, capture_output=True)
    if checker:
        # Model an interrupted Tunix FAT mount: the clean-shutdown bit in
        # reserved FAT entry 1 is clear in every mirror.
        with fat.open('r+b') as volume:
            boot = volume.read(512)
            sector_bytes, = struct.unpack_from('<H', boot, 11)
            reserved, = struct.unpack_from('<H', boot, 14)
            sectors_per_fat, = struct.unpack_from('<I', boot, 36)
            for index in range(boot[16]):
                offset = sector_bytes * (reserved + index * sectors_per_fat) + 4
                volume.seek(offset)
                flags, = struct.unpack('<I', volume.read(4))
                volume.seek(offset)
                volume.write(struct.pack('<I', flags & ~(1 << 27)))
    first = (image.stat().st_size + (1 << 20) - 1) // (1 << 20) * 2048
    content = fat.read_bytes()
    with image.open('r+b') as disk:
        disk.seek(446 + 16)
        entry = bytearray(16)
        entry[4] = 0x0c
        struct.pack_into('<II', entry, 8, first, len(content) // 512)
        disk.write(entry)
        disk.seek(first * 512)
        disk.write(content)
    if checker:
        # A second offline volume exercises e2fsck and ordering across rows.
        ext2 = work / 'secondary.raw'
        with ext2.open('wb') as file:
            file.truncate(16 << 20)
        subprocess.run(['mke2fs', '-q', '-t', 'ext2', '-b', '4096', '-O',
                        'none,filetype,sparse_super,large_file', str(ext2)], check=True)
        with ext2.open('r+b') as file:
            file.seek(1024 + 58)
            file.write(b'\0\0')
        with image.open('r+b') as disk:
            start = image.stat().st_size // 512
            entry = bytearray(16)
            entry[4] = 0x83
            struct.pack_into('<II', entry, 8, start, ext2.stat().st_size // 512)
            disk.seek(446 + 32)
            disk.write(entry)
            disk.seek(start * 512)
            disk.write(ext2.read_bytes())
    # The existing root image tool preserves the exact partition size in its MBR.
    with image.open('rb') as disk:
        disk.seek(454)
        start, sectors = struct.unpack('<II', disk.read(8))
        disk.seek(start * 512)
        root = disk.read(sectors * 512)
    extracted = work / 'mount-root.raw'
    extracted.write_bytes(root)
    root_uuid = str(uuid.UUID(bytes=root[1024+104:1024+120]))
    fstab = work / 'fstab'
    fstab.write_text(f'tunix:{root_uuid} / {root_fs} rw 0 {1 if checker else 0}\n'
                     f'LABEL=MOUNTFAT /mnt/startup fat32 rw,nosuid,nodev,noexec 0 {2 if checker else 0}\n'
                     'disk0p127 /mnt/missing ext2 nofail 0 0\n'
                     'tunix:disk0p2 /mnt/noauto fat32 noauto 0 2\n'
                     + ('tunix:disk0p3 /mnt/ext2-preen ext2 ro 0 1\n' if checker else ''))
    for command in ('mkdir /mnt/startup', 'mkdir /mnt/noauto', 'mkdir /mnt/ext2-preen', 'rm /etc/fstab', f'write {fstab} /etc/fstab'):
        subprocess.run(['debugfs', '-w', '-R', command, str(extracted)], check=True, capture_output=True)
    marker = work / 'mount-test.txt'
    marker.write_text('same-medium root/FAT mount fixture\n')
    subprocess.run(['debugfs', '-w', '-R', f'write {marker} /etc/mount-test', str(extracted)], check=True, capture_output=True)
    with image.open('r+b') as disk:
        disk.seek(start * 512)
        disk.write(extracted.read_bytes())


def verify(image, output, checker=False):
    with Path(image).open('rb') as disk:
        if checker:
            # The third volume was mounted read-only, so its clean bit and
            # repaired metadata must survive independently of later guest flushes.
            disk.seek(446 + 32 + 8)
            start, sectors = struct.unpack('<II', disk.read(8))
            disk.seek(start * 512)
            repaired = disk.read(sectors * 512)
            assert struct.unpack_from('<H', repaired, 1024 + 58)[0] == 1
            ext2 = Path(output) / 'secondary.raw'
            ext2.write_bytes(repaired)
            subprocess.run(['e2fsck', '-fn', str(ext2)], check=True, capture_output=True)
            ext2.unlink()
        disk.seek(446 + 16 + 8)
        first, count = struct.unpack('<II', disk.read(8))
        disk.seek(first * 512)
        raw = Path(output) / 'mount-fat.raw'
        raw.write_bytes(disk.read(count * 512))
    checked = subprocess.run(['fsck.fat', '-n', str(raw)], capture_output=True)
    (Path(output) / 'mount-fat.fsck.txt').write_bytes(checked.stdout + checked.stderr)
    assert checked.returncode == 0, checked.stdout.decode(errors='replace')
    saved = subprocess.check_output(['mtype', '-i', str(raw), '::/persistent.txt'])
    assert saved == b'mount persistence\n', saved
    raw.unlink()
