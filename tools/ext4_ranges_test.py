#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Check mixed ext4 range edits, space exhaustion and reuse against a byte model."""

import argparse
from pathlib import Path
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('directory', type=Path)
    parser.add_argument('--test', required=True, type=Path)
    parser.add_argument('--seed', default=1337, type=int)
    args = parser.parse_args()
    for block in (1024, 2048, 4096):
        for mode in ('ordered', 'writeback', 'journal'):
            directory = args.directory / f'{mode}-{block}'
            directory.mkdir(parents=True, exist_ok=True)
            image = directory / 'ranges.raw'
            image.unlink(missing_ok=True)
            with image.open('xb') as stream:
                stream.truncate(48 << 20)
            subprocess.run(['mkfs.ext4', '-qF', '-b', str(block), '-O', 'fast_commit',
                            '-g', '1024', '-m', '0', image], check=True)
            seed = args.seed + block
            print(f'{block}, {mode}, seed {seed}', flush=True)
            subprocess.run([args.test.resolve(), image.name, mode, str(seed)],
                           cwd=directory, check=True)
            subprocess.run(['e2fsck', '-fn', image], check=True)
            for name in ('alpha', 'beta', 'gamma'):
                actual = subprocess.check_output(['debugfs', '-R', f'cat /{name}', image],
                                                 stderr=subprocess.DEVNULL)
                assert actual == (directory / name).read_bytes(), (image, name)
            print('PASS: ext4 range edits, ENOSPC, reuse and independent readback', flush=True)


if __name__ == '__main__':
    main()
