#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Build a disposable signed snapshot for live installation of the real compiler packages."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile
import shutil

import ports
import tpkg
import tpkg_repo


def prepare(build, lock, output):
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as tmp:
        tmp = Path(tmp)
        tree = tmp / 'overlay'
        shutil.copytree(output.parent / 'manager/ports-root', tree, symlinks=True)
        share = tree / 'usr/share/toolchain-repository'
        share.mkdir()
        key = tmp / 'key'
        subprocess.run(['openssl', 'genpkey', '-algorithm', 'ED25519', '-out', key], check=True)
        subprocess.run(['openssl', 'pkey', '-in', key, '-pubout', '-out', share / 'pubkey'], check=True)
        subprocess.run(['python3', 'tools/tpkg.py', 'repo', 'create', share / 'repo', '--key', key,
                        '--lock', lock], check=True)
        # Exercise an actual upgrade with unchanged upstream version. The
        # fixture's second packaging revision adds one new owned data file.
        make = tmp / 'make'
        shutil.copytree(build / 'packages/make/root', make, symlinks=True)
        marker = make / 'usr/share/make-upgrade-test'
        marker.write_text('new packaging revision\n')
        manifest = json.loads((build / 'packages/make/manifest.json').read_text())
        manifest.update(package_revision=manifest['package_revision'] + 1, files=ports.inventory(make))
        upgrade = tmp / 'make.tpkg'
        tpkg.pack(upgrade, manifest, make)
        tpkg_repo.publish(share / 'upgrade', key, [upgrade])
        previous = output / 'ports-root'
        if previous.exists():
            previous.rename(tmp / 'old-overlay')
        tree.rename(previous)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    parser.add_argument('lock', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    prepare(args.build, args.lock, args.output)
