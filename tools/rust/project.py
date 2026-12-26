#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Export one Cargo.lock's crates.io sources for offline cross or native builds."""

import argparse
import os
import re
import shutil
import subprocess
import sys
import tarfile
import tempfile
from pathlib import Path

from sources import cargo_config, registry_packages, vendor


def export_project(slot, cache, lock, destination):
    if destination.exists() or destination.is_symlink():
        raise ValueError(f'choose an unused destination: {destination}')
    # Do not evaluate a project manifest or a build script while fetching.
    # Local path dependencies stay with the caller's own source tree.
    destination.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=destination.parent) as temp:
        work = Path(temp)
        snapshot = work / 'Cargo.lock'
        shutil.copyfile(lock, snapshot)
        seen = set()
        for key, name, checksum in registry_packages(snapshot):
            if (
                not re.fullmatch(r'[A-Za-z0-9_-]+', name)
                or not re.fullmatch(r'[0-9a-f]{64}', checksum)
                or key in seen
            ):
                raise ValueError('invalid or duplicate locked crate: ' + key)
            seen.add(key)
        # The compiler cache uses links into a release-specific patched tree.
        # Materialize them for transfer so an SDK refresh cannot retarget a
        # project's input files and the export works on a different machine.
        vendor(slot, cache, snapshot, work / 'linked')
        tree = work / 'export'
        shutil.copytree(work / 'linked', tree / 'vendor')
        cargo_config(tree / '.cargo')
        tree.rename(destination)
    return destination / '.cargo/config.toml'


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--slot', type=Path, required=True, help=argparse.SUPPRESS)
    parser.add_argument('--cache', type=Path, required=True, help=argparse.SUPPRESS)
    parser.add_argument(
        '--fetch', action='store_true', help='fetch missing pinned crates.io archives'
    )
    parser.add_argument('lock', type=Path, help='project Cargo.lock')
    parser.add_argument('destination', type=Path, help='new directory for vendor/ and .cargo/')
    args = parser.parse_args()
    if not args.fetch:
        os.environ['RUST_OFFLINE'] = '1'
    try:
        print(export_project(args.slot, args.cache, args.lock, args.destination.absolute()))
    except (
        ValueError,
        KeyError,
        TypeError,
        OSError,
        tarfile.TarError,
        subprocess.CalledProcessError,
    ) as error:
        sys.exit('Rust source export failed: ' + str(error))
