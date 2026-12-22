# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Seed a disposable guest with real, pre-rename desktop packages."""
import argparse
import fcntl
import json
from pathlib import Path
import tempfile

import port_contracts
import ports
import tpkg_abi
import root_image
import tpkg
from tpkg_image import ASSEMBLY
from tpkg_workflow import DEFAULT_CACHE

UPGRADE = ('tunix-compositor', 'tunix-desktop', 'libwlroots-0.20')


def build_fixture(build, previous):
    installed = json.loads((build / 'ports-root' / ASSEMBLY).read_bytes())
    current = {record['name']: record for record in installed['packages']}
    runtime = {name: (record, build / 'packages' / name / 'root') for name, record in current.items()}
    cache = tpkg.Cache(DEFAULT_CACHE)
    files = [(Path(__file__).with_name('tvvt_upgrade.sh'), 'usr/bin/test-tvvt-upgrade', 0o755)]
    with tempfile.TemporaryDirectory(dir=build) as directory:
        fixture = ports.Ports(Path(directory), sdk=build / 'sdk')
        for name in UPGRADE:
            base = previous / (name + '.tpkg')
            if not base.is_file():
                raise ValueError(f'expected pre-WC archive {base}')
            staged = fixture.build / name
            staged.mkdir()
            old = tpkg.unpack(base, staged, lambda m: m['name'] == name and
                              m['target'] == current[name]['target'], ports.inventory)
            runtime[name] = old, staged / 'root'
            artifact = json.loads((build / 'packages' / name / 'artifact.json').read_bytes())
            archive = cache.blob(artifact['sha256'])
            if tpkg.file_hash(archive) != artifact['sha256']:
                raise ValueError('bad cached upgrade archive for ' + name)
            files.append((archive, 'home/' + name + '.tpkg', 0o600))

        # Some previous releases predate the interface index. Inspect the
        # verified payloads against the exact libraries in the test image.
        legacy = {n: m for n, (m, _) in runtime.items() if 'interfaces' not in m}
        images = {n: tpkg_abi.scan(runtime[n][1], m['files']) for n, m in legacy.items()}
        providers = {n: m['interfaces'] for n, (m, _) in runtime.items() if n not in legacy}
        libc = tpkg_abi.runtime_interface(fixture.sdk / 'sysroot/lib/libc.so.1')
        for n, abi in port_contracts.describe(legacy, images, providers, {}, libc).items():
            legacy[n]['interfaces'] = abi

        # Reassemble normally so the old root has real ownership, digests
        # and versions in SQLite before the guest runs its own transaction.
        fixture.assemble_payloads(runtime, installed['requested'])
        image = build / 'upgrade.img'
        with image.with_suffix('.img.lock').open('a') as lock:
            fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
            root_image.create(image, build / 'userspace', 'busybox', login='autologin',
                              replace=True, size_mb=512, packages=fixture.build / 'ports-root',
                              fixture_files=files)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build_dir', type=Path)
    parser.add_argument('previous', type=Path)
    args = parser.parse_args()
    build_fixture(args.build_dir.resolve(), args.previous)
