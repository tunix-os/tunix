#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Fetch and verify the pinned FreeBSD 15.0 TCP interoperability image."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import urllib.request

NAME = 'FreeBSD-15.0-RELEASE-amd64-BASIC-CLOUDINIT-ufs.qcow2.xz'
URL = 'https://download.freebsd.org/releases/VM-IMAGES/15.0-RELEASE/amd64/Latest/' + NAME
SHA256 = '7b70f210fa737c53c911f6298e5640f19ae692fbf457dd26dae6f1bfd7a709b8'
IMAGE_SHA256 = 'aad747926ecf4f393078031b99c8dfbca7eea0810517340baae4dc6d1a411d60'


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def prepare(directory):
    directory.mkdir(parents=True, exist_ok=True)
    compressed = directory / NAME
    if not compressed.exists():
        partial = compressed.with_suffix('.partial')
        urllib.request.urlretrieve(URL, partial)
        partial.rename(compressed)
    if digest(compressed) != SHA256:
        raise RuntimeError('FreeBSD image does not match the pinned official checksum')
    image = compressed.with_suffix('')
    if not image.exists():
        partial = image.with_suffix('.partial')
        with partial.open('wb') as output:
            subprocess.run(['xz', '-dc', str(compressed)], stdout=output, check=True)
        partial.rename(image)
    if digest(image) != IMAGE_SHA256:
        raise RuntimeError('Decompressed FreeBSD image differs from the pinned image')
    metadata = {'release': 'FreeBSD 15.0-RELEASE amd64', 'url': URL,
                'compressed_sha256': SHA256, 'image_sha256': IMAGE_SHA256}
    (directory / 'freebsd-tcp-peer.json').write_text(json.dumps(metadata, indent=2) + '\n')
    print(image)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--directory', type=Path, default=Path('build/network-peers'))
    prepare(parser.parse_args().directory)
