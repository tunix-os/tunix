#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Run a native-only bootstrap recipe when its locked build inputs change."""
import argparse
import fcntl
import json
from pathlib import Path
import subprocess
import sys

import root_image
import tpkg
from native_package_extract import recover
from port_sources import fetch_file
from ports import atomic_json, digest


def build_native(name, build, overlay, lock):
    directory = build / 'native-products'
    directory.mkdir(parents=True, exist_ok=True)
    recipe = Path('ports') / name
    source = json.loads((recipe / 'package.json').read_text())['source']
    archive = build / 'distfiles' / (source['sha256'] + '.tar')
    fetch_file(source['url'], archive, source['sha256'])
    inputs = dict(recipe=digest(recipe, skip=recipe / 'package-outputs.json'),
                  source=source['sha256'], compiler_lock=tpkg.file_hash(lock),
                  sdk=tpkg.file_hash(build / 'sdk/sdk.json'),
                  script=tpkg.file_hash(Path('tests/toolchain') / ('native-' + name + '.sh')),
                  extraction=tpkg.file_hash(Path(__file__).with_name('native_package_extract.py')))
    product = directory / name
    receipt = directory / (name + '.json')
    # The two native products share the root-image builder and serial fixture.
    with (build / 'ports-vm.lock').open('a') as guard:
        fcntl.flock(guard, fcntl.LOCK_EX)
        if product.is_dir() and receipt.is_file():
            old = json.loads(receipt.read_text())
            if old['inputs'] == inputs and old['tree'] == digest(product):
                print('Reused native guest build:', name)
                return
        subprocess.run([sys.executable, 'tools/sdk_guest_test.py', '--build-dir', build,
                        '--toolchain-root', overlay, '--' + name + '-source', archive],
                       check=True, close_fds=False)
        volume = build / f'ports-vm/sdk-results/bios-amd-root-shell-one-disk.{root_image.DEFAULT_FILESYSTEM}.raw'
        recover(volume, name, directory)
        atomic_json(receipt, dict(inputs=inputs, tree=digest(product)))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('name', choices=('perl', 'libtool'))
    parser.add_argument('build', type=Path)
    parser.add_argument('overlay', type=Path)
    parser.add_argument('lock', type=Path)
    args = parser.parse_args()
    build_native(args.name, args.build.resolve(), args.overlay.resolve(), args.lock.resolve())
