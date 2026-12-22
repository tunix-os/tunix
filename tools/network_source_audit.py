#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Verify the pinned reference subset and inventory direct include dependencies.

This is intentionally not a preprocessor or proof of dependency closure. Conditional
includes remain visible so omitted configurations still receive an explicit review.
"""
import argparse
import hashlib
import json
from pathlib import Path, PurePosixPath
import re


def audit(root):
    manifest = json.loads((root / 'sources.json').read_text())
    if not re.fullmatch(r'[0-9a-f]{40}', manifest['revision']):
        raise ValueError('source revision must be an exact commit')
    seen = set()
    entries = []
    for item in manifest['files']:
        name = item['path']
        path = PurePosixPath(name)
        if path.is_absolute() or '..' in path.parts or str(path) != name or name in seen:
            raise ValueError(f'invalid or duplicate source path: {name}')
        seen.add(name)
        data = (root / 'upstream' / name).read_bytes()
        if hashlib.sha256(data).hexdigest() != item['sha256']:
            raise ValueError(f'upstream source changed: {name}')
        includes = re.findall(r'^\s*#\s*include\s*[<"]([^>"\n]+)[>"]',
                              data.decode('utf-8'), re.MULTILINE)
        entries.append({'path': name, 'direct_includes': sorted(set(includes))})
    if not entries:
        raise ValueError('empty source inventory')
    policy = json.loads((root / 'dependencies.json').read_text())
    if policy['revision'] != manifest['revision']:
        raise ValueError('dependency policy revision differs from source pin')
    includes = {name for entry in entries for name in entry['direct_includes']}
    if includes != set(policy['includes']):
        raise ValueError('dependency inventory changed; review missing/stale classifications')
    categories = {'excluded', 'authority', 'synchronization', 'memory', 'workers',
                  'timers', 'observation', 'configuration', 'primitives', 'crypto',
                  'sockets', 'interfaces', 'checksum', 'build-profile',
                  'protocol-definition'}
    if any(value not in categories for value in policy['includes'].values()):
        raise ValueError('unknown dependency classification')
    return {'revision': manifest['revision'], 'dependency_closure_complete': False,
            'classified_direct_includes': len(includes),
            'sources': entries}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--source-root', type=Path,
                        default=Path(__file__).resolve().parents[1] / 'third_party/freebsd-net')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    try:
        report = audit(args.source_root)
    except (OSError, ValueError, KeyError) as error:
        parser.exit(1, f'network source audit: {error}\n')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(json.dumps(report, indent=2) + '\n')
    print(f"PASS: {len(report['sources'])} pinned FreeBSD source hashes; direct include inventory written")


if __name__ == '__main__':
    main()
