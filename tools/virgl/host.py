#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Build a private virglrenderer for the pinned QEMU. Never install into the host OS."""

import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from port_sources import fetch_file

# Upstream 1.3.0, MIT. Retain the source and its notices alongside the build.
REV = 'ca50e008863837e094747a69974dde3ae148aeaa'
URL = f'https://gitlab.freedesktop.org/virgl/virglrenderer/-/archive/{REV}/virglrenderer-{REV}.tar.gz'
DIGEST = '56170f8caa1bb642a2624b649e3bcca095ec2834814e5c308efc8a85a709e4ce'


def build(root, jobs):
    # The caller holds the QEMU build lock. Give revised patches their own
    # source and prefix so an existing emulator keeps its previous library.
    patches = sorted(HERE.glob('*.patch'))
    key = hashlib.sha256(Path(__file__).read_bytes())
    for patch in patches:
        key.update(patch.read_bytes())
    directory = root / ('virglrenderer-' + key.hexdigest()[:16])
    archive = root / (DIGEST + '.tar.gz')
    fetch_file(URL, archive, DIGEST)
    directory.mkdir(exist_ok=True)
    source, objects = directory / 'src', directory / 'obj'
    if not source.exists():
        with tempfile.TemporaryDirectory(dir=directory) as tmp:
            with tarfile.open(archive) as tar:
                tar.extractall(tmp, filter='data')
            tree, = Path(tmp).iterdir()
            for patch in patches:
                subprocess.run(['patch', '-p1', '--batch', '--fuzz=0', '-i', patch],
                               cwd=tree, stdout=sys.stderr, check=True)
            tree.rename(source)
    prefix = directory / 'local'
    # The host's default Python may be a project environment, even on a
    # distribution with Meson and python3-yaml installed together.
    for python in (Path(sys.executable), Path('/usr/bin/python3')):
        if python.is_file() and not subprocess.call([python, '-c', 'import yaml'],
                                                     stderr=subprocess.DEVNULL):
            break
    else:
        raise SystemExit('Install python3-yaml for the local VirGL renderer')
    os.environ['PATH'] = str(python.parent) + os.pathsep + os.environ['PATH']
    subprocess.run(['meson', 'setup', objects, source, '--prefix', prefix,
                    '--libdir=lib',
                    '--buildtype=release', '-Dtests=false', '-Dvenus=false',
                    '-Dplatforms=egl,glx'], stdout=sys.stderr, check=True)
    subprocess.run(['ninja', '-j', str(jobs), '-C', objects, 'install'],
                   stdout=sys.stderr, check=True)
    return prefix


if __name__ == '__main__':
    # Print only the prefix on stdout for the configure script.
    print(build(Path(sys.argv[1]).resolve(), int(sys.argv[2])))
