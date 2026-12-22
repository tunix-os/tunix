#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Stage checksum-pinned releases and their Tunix patch series for offline native builds."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tarfile
import tempfile

from port_sources import fetch_file

ROOT = Path(__file__).resolve().parents[1]


def bundle(build, output):
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        tmp = Path(tmp)
        hashes = []

        def member(info):
            # Bundle identity follows the locked bytes across machines and retries.
            info.uid = info.gid = info.mtime = 0
            info.uname = info.gname = ''
            info.mode = 0o644
            return info

        def add(archive, source, name):
            archive.add(source, arcname=name, recursive=False, filter=member)
            with source.open('rb') as stream:
                hashes.append(hashlib.file_digest(stream, 'sha256').hexdigest() + '  ' + name)

        with tarfile.open(tmp / 'sources.tar', 'w') as archive:
            for name in ('gmp', 'mpfr', 'mpc', 'binutils', 'gcc', 'make', 'autoconf',
                         'automake', 'libtool', 'ed'):
                recipe = json.loads((ROOT / 'ports' / name / 'package.json').read_text())
                source = recipe['source']
                path = build / 'distfiles' / (source['sha256'] + '.tar')
                fetch_file(source['url'], path, source['sha256'])
                if source['url'].endswith('.tar.lz'):
                    # The seed has GNU tar and xz. Preserve the verified
                    # release contents without a guest lzip prerequisite.
                    with (tmp / 'decoded.tar').open('wb') as decoded:
                        subprocess.run(['lzip', '-dc', path], stdout=decoded, check=True)
                    path = tmp / 'decoded.tar'
                add(archive, path, name + '.archive')
                patches = ROOT / 'ports' / name / 'patches'
                if name == 'gcc':
                    files = [ROOT / 'toolchain/patches/gcc-15.2.0.patch']
                elif (patches / 'series').exists():
                    files = [patches / line for line in (patches / 'series').read_text().splitlines()
                             if line and not line.startswith('#')]
                else:
                    files = []
                for i, patch in enumerate(files):
                    add(archive, patch, f'{name}-{i:03d}.patch')
            # Both GCC 15.2 and binutils 2.46 generated their configure files
            # with this pair. They must not replace the normal maintainer set.
            for project, version, checksum in (
                    ('autoconf', '2.69', '64ebcec9f8ac5b2487125a86a7760d2591ac9e1d3dbd59489633f9de62a57684'),
                    ('automake', '1.15.1', 'af6ba39142220687c500f79b4aa2f181d9b24e4f8d8ec497cea4ba26c64bedaf')):
                url = f'https://ftp.gnu.org/gnu/{project}/{project}-{version}.tar.xz'
                path = build / 'distfiles' / (checksum + '.tar')
                fetch_file(url, path, checksum)
                add(archive, path, project + '-regen.archive')
            (tmp / 'SHA256SUMS').write_text('\n'.join(hashes) + '\n')
            archive.add(tmp / 'SHA256SUMS', arcname='SHA256SUMS', filter=member)
        (tmp / 'sources.tar').replace(output)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    bundle(args.build.resolve(), args.output.resolve())
