#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Recover a staged package from a completed, offline guest build."""
import argparse
from pathlib import Path
import subprocess
import tarfile
import tempfile


def recover(volume, name, destination):
    if not name.isascii() or not name.isalnum():
        raise ValueError('invalid native product name')
    destination.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=destination) as work:
        work = Path(work)
        archive = work / 'product.tar'
        with archive.open('wb') as out:
            subprocess.run(['debugfs', '-R', 'cat /tmp/native-' + name + '-package.tar', volume],
                           stdout=out, check=True)
        tree = work / 'payload'
        tree.mkdir()
        with tarfile.open(archive) as source:
            def package_member(member, destination):
                safe = tarfile.data_filter(member, destination)
                # The standard data filter leaves directory modes to umask.
                # Package paths shared with other ports require exact modes.
                if safe.isdir():
                    return safe.replace(mode=member.mode & 0o755)
                return safe
            source.extractall(tree, filter=package_member)
        if {p.name for p in tree.iterdir()} != {'usr'} or (tree / 'usr').is_symlink():
            raise ValueError('native build must install under /usr')
        old = destination / name
        if old.exists():
            old.rename(work / 'old')
        try:
            tree.rename(old)
        except OSError:
            if (work / 'old').exists():
                (work / 'old').rename(old)
            raise


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('volume', type=Path)
    parser.add_argument('name')
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    recover(args.volume, args.name, args.output)
