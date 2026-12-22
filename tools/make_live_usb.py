#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Build a self-contained Tunix UEFI live USB as a regular file."""

import argparse
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import uuid

import root_image
from usb_image import write_disk


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--programs', type=Path, required=True)
    parser.add_argument('--packages', type=Path)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--size-mb', type=int, required=True, help='root size in MiB')
    parser.add_argument('--filesystem', choices=root_image.FILESYSTEM_FEATURES,
                        default=root_image.DEFAULT_FILESYSTEM)
    parser.add_argument('--root-options', default=None)
    parser.add_argument('--grub-dir', required=True)
    parser.add_argument('--gfxpayload', required=True)
    parser.add_argument('--login', choices=('firstboot', 'demo'), default='demo')
    args = parser.parse_args()
    if os.path.lexists(args.output):
        parser.error('output already exists; choose a new path to preserve the existing image')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    partuuid = uuid.uuid4()
    try:
        with tempfile.TemporaryDirectory(prefix='.tunix-live-', dir=args.output.parent) as directory:
            work = Path(directory)
            esp, root = work / 'esp', work / 'volume'
            subprocess.run([sys.executable, Path(__file__).with_name('make_uefi.py'),
                            '--kernel', args.kernel, '--output', esp, '--esp-only',
                            '--grub-dir', args.grub_dir, '--gfxpayload', args.gfxpayload,
                            '--root-source', f'PARTUUID={partuuid}'], check=True)
            root_image.create(root, args.programs, 'busybox', size_mb=args.size_mb,
                              packages=args.packages, login=args.login, partition_only=True,
                              filesystem=args.filesystem, root_options=args.root_options)
            write_disk(work, args.output, esp, root, partuuid, replace=False)
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError) as error:
        parser.exit(1, f'live USB image build failed: {error}\n')
    print(f'{args.output}: Tunix UEFI live USB, {args.filesystem} root PARTUUID={partuuid}')


if __name__ == '__main__':
    main()
