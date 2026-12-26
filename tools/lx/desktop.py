#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Build Linux client fixtures without installing packages or running target programs."""

import json
import os
import shutil
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile

from archives import pinned

HERE = Path(__file__).resolve().parent
PIXBUF = HERE.parents[1] / 'ports/gdk-pixbuf/package.json'
ARCH = 'x86_64-linux-gnu'
LIB = Path('usr/lib') / ARCH


def archives():
    for line in (HERE / 'qt6.txt').read_text().splitlines():
        if line and not line.startswith('#'):
            sha, url = line.split()
            yield sha, url


def prepare(build, jobs, flags):
    destination = build / 'linux-gui'
    cache = build / 'downloads'
    cache.mkdir(exist_ok=True, parents=True)
    with tempfile.TemporaryDirectory(dir=build) as work:
        staging = Path(work) / 'staging'
        # These are binary archives. Only extract data, no dpkg transaction
        # or maintainer script. The helper never runs their Qt host tools.
        for sha, url in archives():
            file = cache / Path(url).name
            pinned(file, url, sha)
            subprocess.run(['dpkg-deb', '--extract', file, staging], check=True)

        # Use our pinned GdkPixbuf and built-in PNG instead of depending on
        # third-party image loader processes and their own loader trees.
        config = json.loads(PIXBUF.read_text())
        pin = config['source']
        file = cache / Path(pin['url']).name
        pinned(file, pin['url'], pin['sha256'])
        with tarfile.open(file) as package:
            package.extractall(work, filter='data')
        source = Path(work) / ('gdk-pixbuf-' + config['package_version'])
        env = dict(os.environ, CFLAGS=flags, CXXFLAGS=flags)
        obj = Path(work) / 'obj'
        subprocess.run(
            [
                'meson',
                'setup',
                obj,
                source,
                '--prefix=/usr',
                '--libdir=lib/' + ARCH,
                '--wrap-mode=nofallback',
                *config['configure_args'],
            ],
            check=True,
            env=env,
        )
        subprocess.run(
            ['ninja', '-C', obj, '-j', jobs, 'install'],
            check=True,
            env=dict(env, DESTDIR=str(staging)),
        )
        shutil.copyfile(source / 'COPYING', staging / 'COPYING.pixbuf')
        if destination.exists():
            destination.rename(Path(work) / 'previous')
        staging.rename(destination)


if __name__ == '__main__':
    prepare(Path(sys.argv[1]).resolve(), sys.argv[2], ' '.join(sys.argv[3:]))
