#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Generate/check ordinary disposable ext2 files; never mount or open host disks."""
import argparse
from pathlib import Path
import subprocess
import struct


def run(command, output):
    result = subprocess.run(command, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    output.write_bytes(result.stdout)
    if result.returncode:
        raise RuntimeError(f'{command[0]} failed ({result.returncode}); see {output}')


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('output', type=Path)
    parser.add_argument('--test', type=Path, required=True)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    root = args.output / 'root'
    root.mkdir(exist_ok=True)
    for n in range(3000):
        (root / (f'entry-{n:05d}-' + 'x' * 70)).write_bytes(b'data\n')
    (root / 'éÿz').write_bytes(b'high-byte filename\n')
    variants = [(1024, 256, 1, 1), (2048, 256, 1, 1), (4096, 256, 1, 1), (1024, 128, 1, 1)]
    variants += [(1024, 256, version, flags) for version in range(3) for flags in (1, 2) if (version, flags) != (1, 1)]
    for block, inode, version, flags in variants:
        out = args.output / f'{block}-{inode}-hash{version}-flags{flags}'
        out.mkdir(exist_ok=True)
        image, modified = out / 'original.raw', out / 'modified.raw'
        with image.open('wb') as stream:
            stream.truncate(64 << 20)
        run(['mke2fs', '-q', '-F', '-t', 'ext2', '-b', str(block), '-I', str(inode),
             '-O', 'none,filetype,ext_attr,sparse_super,large_file,resize_inode,dir_index',
             '-d', str(root), str(image)], out / 'mkfs.log')
        # Only disposable fixture bytes: choose all traditional hash variants
        # before the independent index builder runs.
        with image.open('r+b') as stream:
            stream.seek(1024 + 252)
            stream.write(bytes([version]))
            stream.seek(1024 + 352)
            stream.write(struct.pack('<I', flags))
        result = subprocess.run(['e2fsck', '-fyD', str(image)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (out / 'index.log').write_bytes(result.stdout)
        if result.returncode not in (0, 1, 2):
            raise RuntimeError('e2fsck index construction failed')
        run([str(args.test), str(image), str(modified)], out / 'test.log')
        run(['e2fsck', '-fn', str(modified)], out / 'fsck.log')
        # Rebuild the indexes independently and require another clean check.
        result = subprocess.run(['e2fsck', '-fyD', str(modified)], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
        (out / 'reindex.log').write_bytes(result.stdout)
        if result.returncode not in (0, 1, 2):
            raise RuntimeError('external reindex failed')
        run(['e2fsck', '-fn', str(modified)], out / 'reindex-check.log')
        print(f'PASS: indexed ext2 {block}-byte blocks/{inode}-byte inodes/hash{version}/flags{flags}, mutation and external fsck', flush=True)


if __name__ == '__main__':
    main()
