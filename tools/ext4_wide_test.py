#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Requires a host filesystem supporting sparse files larger than 16 TiB."""
import argparse
import os
from pathlib import Path
import subprocess


def exercise(path, test, mode):
    with path.open('xb') as f:
        f.truncate(17 << 40)
    subprocess.run(['mkfs.ext4', '-Fq', '-i', '1048576', '-b', '4096', '-O', 'fast_commit',
                    '-E', 'lazy_itable_init=1,lazy_journal_init=1,nodiscard', path], check=True)
    subprocess.run([test, path, mode], check=True)
    result = subprocess.run(['e2fsck', '-p', path])
    assert result.returncode in (0, 1)
    subprocess.run(['e2fsck', '-fn', path], check=True)
    with path.open('rb') as f:
        for logical, byte in [*((i * 2, 0x30 + i) for i in range(8)), (12 << 28, 0x75)]:
            name = 'fast' if logical == (12 << 28) and mode == 'fast' else 'upper'
            physical = int(subprocess.check_output(
                ['debugfs', '-R', f'bmap /{name} {logical}', path], stderr=subprocess.DEVNULL))
            assert physical >= 1 << 32, physical
            assert os.pread(f.fileno(), 4096, physical * 4096) == bytes([byte]) * 4096
    print(f'PASS: Linux tools recovered ext4 {mode} high addresses and contents', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('directory', type=Path)
    parser.add_argument('--test', type=Path, required=True)
    args = parser.parse_args()
    args.directory.mkdir(parents=True, exist_ok=True)
    for kind in ('fast', 'journal'):
        image = args.directory / (kind + '.raw')
        image.unlink(missing_ok=True)
        exercise(image, args.test, kind)
        image.unlink()
