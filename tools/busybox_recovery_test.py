#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Boot an older disposable root without sh; preserve it and use embedded commands."""
import argparse
import hashlib
from pathlib import Path
import subprocess
import sys
import tempfile
import root_image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--vendor', choices=('amd', 'intel'), default='amd')
    args = parser.parse_args()
    build = args.build_dir.resolve()
    output = build / 'recovery-results'
    output.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='legacy-', dir=output) as temporary:
        source = Path(temporary) / 'root.img'
        root_image.create(source, build / 'userspace', 'keytest', login='autologin', filesystem='ext2')
        before = hashlib.sha256(source.read_bytes()).hexdigest()
        # This is what an ordinary rebuild does when a user already has a disk.
        root_image.create(source, build / 'userspace', 'busybox', login='autologin', filesystem='ext2')
        assert hashlib.sha256(source.read_bytes()).hexdigest() == before
        subprocess.run([sys.executable, str(Path(__file__).with_name('ahci_test.py')),
                        '--profile', 'root', '--shell', '--shell-kind', 'busybox', '--one-disk',
                        '--vendor', args.vendor, '--root-source', str(source),
                        '--executables', str(build / 'userspace'),
                        '--disk', str(build / 'images/tunix.img'), '--output', str(output)], check=True)
        assert hashlib.sha256(source.read_bytes()).hexdigest() == before
        serial = (output / f'bios-{args.vendor}-root-shell-one-disk.serial').read_text()
        assert 'init: disk sh absent; using embedded recovery shell' in serial
    print('PASS: preserved old ext2 image and launched embedded BusyBox recovery shell')


if __name__ == '__main__':
    main()
