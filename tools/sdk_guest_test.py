#!/usr/bin/env python3
"""Run staged SDK applications in a disposable Tunix ext2 root, never on Linux."""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import root_image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--uefi', action='store_true')
    parser.add_argument('--pressure', action='store_true')
    parser.add_argument('--coreutils', action='store_true')
    args = parser.parse_args()
    build = args.build_dir.resolve()
    if args.coreutils:
        recipe = json.loads(Path('ports/coreutils/package.json').read_text())
        expected = {entry['to'] for entry in recipe['install_files']
                    if entry['to'].startswith('usr/bin/')}
        installed = {str(path.relative_to(build / 'ports-root'))
                     for path in (build / 'ports-root/usr/bin').iterdir()
                     if path.name != 'coreutils-smoke'}
        if not expected <= installed:
            raise RuntimeError('coreutils test payload differs from the reviewed command profile')
    vm = build / 'ports-vm'
    subprocess.run(['make', 'disk', 'disk-uefi', 'root-programs', 'check-gpr', 'BUILD_DIR=' + str(vm),
                    'ROOT_DISK=1', 'ROOT_BOOT_TEST=1', 'BUSYBOX=1', 'BASH=0',
                    'SELF_TESTS=0', 'SCHED_DEBUG=0'], check=True, close_fds=False)
    root = vm / 'sdk-root.img'
    root_image.create(root, vm / 'userspace', 'busybox', replace=True,
                      packages=build / 'ports-root', size_mb=256)
    subprocess.run([sys.executable, 'tools/ahci_test.py', '--profile', 'root', '--shell',
                    '--shell-kind', 'busybox', '--one-disk', '--sdk-smoke', '--root-source', str(root),
                    '--executables', str(vm / 'userspace'), '--disk',
                    str(vm / ('images/tunix-uefi.img' if args.uefi else 'images/tunix.img')),
                    '--output', str(vm / ('sdk-uefi-results' if args.uefi else 'sdk-results')),
                    *(['--uefi'] if args.uefi else []),
                    *(['--sdk-pressure', '--memory-mib', '256'] if args.pressure else []),
                    *(['--coreutils'] if args.coreutils else [])], check=True)
    if (build / 'ports-root/usr/bin/bash').exists():
        serial = next((vm / ('sdk-uefi-results' if args.uefi else 'sdk-results')).glob('*.serial'))
        if 'SDK packaged Bash passed' not in serial.read_text():
            raise RuntimeError('packaged Bash was not qualified by the guest')


if __name__ == '__main__':
    main()
