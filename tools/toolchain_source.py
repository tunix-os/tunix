#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Prepare pinned upstream trees for the bootstrap toolchain."""
import argparse
import hashlib
import json
import shutil
from pathlib import Path
import subprocess
import tarfile
import tempfile

from port_sources import fetch_file

ROOT = Path(__file__).resolve().parents[1]


def prepare(name, workspace):
    if name == 'binutils':
        directory = ROOT / 'ports/binutils'
        recipe = json.loads((directory / 'package.json').read_text())
        url, checksum = (recipe['source'][key] for key in ('url', 'sha256'))
        patches = [directory / 'patches' / line for line in
                   (directory / 'patches/series').read_text().splitlines() if line]
    else:
        url = 'https://ftp.gnu.org/gnu/gcc/gcc-15.2.0/gcc-15.2.0.tar.xz'
        checksum = '438fd996826b0c82485a29da03a72d71d6e3541a83ec702df4271f6fe025d24e'
        patches = [ROOT / 'toolchain/patches/gcc-15.2.0.patch']
    archive = workspace / 'distfiles' / url.rsplit('/', 1)[1]
    fetch_file(url, archive, checksum)
    fingerprint = hashlib.sha256(checksum.encode())
    for patch in patches:
        fingerprint.update(patch.read_bytes())
    fingerprint.update(name.encode())  # Native host dependencies are separate target packages.
    prerequisites = []
    if name == 'gcc':
        for library in ('gmp', 'mpfr', 'mpc'):
            spec = json.loads((ROOT / 'ports' / library / 'package.json').read_text())['source']
            fingerprint.update(spec['sha256'].encode())
            target_archive = archive.parent / spec['url'].rsplit('/', 1)[1]
            fetch_file(spec['url'], target_archive, spec['sha256'])
            prerequisites.append(target_archive)
    parent = workspace / 'source'
    parent.mkdir(parents=True, exist_ok=True)
    target = parent / (name + '-' + fingerprint.hexdigest()[:20])
    if not target.exists():
        with tempfile.TemporaryDirectory(dir=parent) as staging:
            with tarfile.open(archive) as source:
                source.extractall(staging, filter='data')
            tree, = Path(staging).iterdir()
            for patch in patches:
                subprocess.run(['patch', '--batch', '--fuzz=0', '-p1', '-i', patch], cwd=tree, check=True)
            if name == 'gcc':
                for prerequisite in prerequisites:
                    shutil.copyfile(prerequisite, tree / prerequisite.name)
                # The release script checks each prerequisite against its shipped digest.
                subprocess.run(['./contrib/download_prerequisites', '--no-isl', '--no-force'], cwd=tree, check=True)
            tree.rename(target)
    return target


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('name', choices=['gcc', 'gcc-native', 'binutils'])
    parser.add_argument('workspace', type=Path)
    parser.add_argument('record', type=Path)
    args = parser.parse_args()
    source = prepare(args.name, args.workspace.resolve())
    args.record.write_text(str(source) + '\n')
