#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Disposable FAT32 fixtures built by dosfstools/mtools; no mounts or host disks."""
import argparse
import os
from pathlib import Path
import struct
import subprocess

VOLUME_SIZE = 64 * 1024 * 1024
FIRST = 2048
HELLO = b'Hello from FAT32 on disk!\n'
PAYLOAD = bytes((i * 17 + i // 251) & 255 for i in range(262267))


def run(*args):
    return subprocess.run(args, check=True, capture_output=True,
                          env={**os.environ, 'MTOOLS_CODEPAGE': '437', 'LC_ALL': 'C.UTF-8'}).stdout


def volume(directory):
    directory = Path(directory)
    directory.mkdir(parents=True, exist_ok=True)
    path = directory / 'fat32.raw'
    with path.open('wb') as f:
        f.truncate(VOLUME_SIZE)
    run('mkfs.fat', '-F', '32', '-s', '1', '-i', '12345678', str(path))
    source = directory / 'input'
    for name, content in [('HELLO.TXT', HELLO), ('Long file name.txt', b'long name\n'),
                          ('caf\u00e9.txt', b'utf8 name\n'), ('empty', b''), ('payload.bin', PAYLOAD),
                          ('snowman \u2603.txt', b'unicode long name\n'), ('n'*200+'.txt', b'long directory\n'),
                          ('records.bin', b''.join(struct.pack('<I', i) for i in range(4096)))]:
        source.write_bytes(content)
        run('mcopy', '-i', str(path), str(source), '::/' + name)
    run('mmd', '-i', str(path), '::/subdir')
    source.write_bytes(b'nested disk file\n')
    run('mcopy', '-i', str(path), str(source), '::/subdir/nested.txt')
    data = bytearray(path.read_bytes())
    sector = struct.unpack_from('<H', data, 11)[0]
    spc, fats = data[13], data[16]
    reserved = struct.unpack_from('<H', data, 14)[0]
    fat_sectors = struct.unpack_from('<I', data, 36)[0]
    root = struct.unpack_from('<I', data, 44)[0]
    cluster_bytes = sector * spc
    fat = reserved * sector
    base = (reserved + fats * fat_sectors) * sector
    root_offset = base + (root - 2) * cluster_bytes
    # Make the payload genuinely fragmented, preserving standard metadata and
    # content. Reverse its cluster order, then independently verify with mtools.
    entry = next(i for i in range(root_offset, root_offset + cluster_bytes, 32)
                 if data[i:i+11] == b'PAYLOAD BIN')
    first = struct.unpack_from('<H', data, entry + 26)[0] | struct.unpack_from('<H', data, entry + 20)[0] << 16
    chain = []
    while first < 0x0ffffff8:
        chain.append(first)
        first = struct.unpack_from('<I', data, fat + first * 4)[0] & 0x0fffffff
    chain.reverse()
    for n, cluster in enumerate(chain):
        chunk = PAYLOAD[n*cluster_bytes:(n+1)*cluster_bytes].ljust(cluster_bytes, b'\0')
        position = base + (cluster - 2) * cluster_bytes
        data[position:position+cluster_bytes] = chunk
        for copy in range(fats):
            struct.pack_into('<I', data, fat + copy * fat_sectors * sector + cluster * 4,
                             chain[n+1] if n+1 < len(chain) else 0x0fffffff)
    struct.pack_into('<H', data, entry + 26, chain[0] & 0xffff)
    struct.pack_into('<H', data, entry + 20, chain[0] >> 16)
    path.write_bytes(data)
    assert run('mtype', '-i', str(path), '::/payload.bin') == PAYLOAD
    (directory / 'fsck.txt').write_bytes(run('fsck.fat', '-n', str(path)))
    source.unlink()
    return path


def disk(directory):
    data = volume(directory).read_bytes()
    result = bytearray(FIRST * 512)
    result[510:512] = b'\x55\xaa'
    result[450] = 0x0c
    struct.pack_into('<II', result, 454, FIRST, len(data) // 512)
    return result + data


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    volume(args.output)
