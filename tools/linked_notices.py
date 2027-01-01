#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2027 Tunix contributors
"""Carry the notices for statically linked archives into the containing package."""

import argparse
import json
from pathlib import Path

from port_notices import read_text


def collect(root, archives):
    assembly = json.loads((root / '.tpkg-assembly.json').read_bytes())
    origins = {p['name']: p for p in assembly['packages']}
    owners = assembly['owners']
    names = {owner for path in archives for owner in owners[path.relative_to(root).as_posix()]}
    for name in sorted(names):
        notice = root / 'usr/share/doc' / name / 'copyright'
        if notice.is_file():
            yield read_text(notice)
            continue

        # Older packages installed COPYING only in their runtime sibling.
        # Require identical recorded source provenance, never a lookup in
        # the current ports tree or the build machine's /usr/share.
        package = origins[name]
        key = package['source_key']
        files = [path for path, providers in owners.items()
                 if path.startswith('usr/share/licenses/') and (root / path).is_file()
                 and not (root / path).is_symlink()
                 and any(p in origins and origins[p]['source_key'] == key for p in providers)]
        if not files:
            raise ValueError(f'{name}: no license material for linked archive')
        source = package['source']
        yield f"Package: {name}\nSource: {source['url']}\nSource-SHA256: {source['sha256']}"
        for path in sorted(files):
            yield f'--- {path} ---\n{read_text(root / path)}'


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('root', type=Path)
    parser.add_argument('archives', nargs='+', type=Path)
    args = parser.parse_args()
    print('\n\n'.join(collect(args.root, args.archives)))
