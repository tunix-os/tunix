#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""A selective Linux-ABI extension rebuild. Never import target code on the host."""

import argparse
import io
from pathlib import Path
import tarfile

from archives import pinned

RELEASE = 'markupsafe-3.0.4'
URL = 'https://files.pythonhosted.org/packages/38/9b/e422a865e1d5d57d0e509b4e0bf1c1a70a7f6382c29a5aa428df994c8bc8/markupsafe-3.0.4.tar.gz'
SHA256 = '2e9ad7dd851bf45fab9f75cbff4cb493fee9979e8d8c7c9c3ee119022518edd6'


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    output = parser.parse_args().output
    cache = output.parent / 'downloads'
    cache.mkdir(exist_ok=True, parents=True)
    data = pinned(cache / Path(URL).name, URL, SHA256)
    output.mkdir(exist_ok=True)
    with tarfile.open(fileobj=io.BytesIO(data), mode='r:gz') as archive:
        # Read only the named regular files. Do not invoke build backends
        # from the sdist or let archive names select filesystem paths.
        for name in (
            'LICENSE.txt',
            '_speedups.c',
            '_speedups.pyi',
            '__init__.py',
            '_native.py',
            'py.typed',
        ):
            package = '' if name == 'LICENSE.txt' else 'src/markupsafe/'
            member = archive.getmember(f'{RELEASE}/{package}{name}')
            if not member.isfile():
                raise ValueError('not a regular source file: ' + name)
            (output / name).write_bytes(archive.extractfile(member).read())


if __name__ == '__main__':
    main()
