#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Exercise the browser and its runtime without granting the browser UID 0."""

import argparse
from contextlib import ExitStack
import subprocess
import sys
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
import root_image  # noqa: E402
from qemu_affinity import sdk_benchmark_args  # noqa: E402


def run():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('base', type=Path)
    parser.add_argument('overlay', type=Path)
    parser.add_argument('script', type=Path)
    parser.add_argument('--output', type=Path)
    parser.add_argument('--cpus', type=int, default=4)
    parser.add_argument('--vendor', choices=['amd', 'intel'], default='amd')
    parser.add_argument('--uefi', action='store_true')
    parser.add_argument('--workload-mib', type=int, default=256)
    args = parser.parse_args()
    vm = args.base.resolve() / 'vm'
    runner = vm / 'native-build'
    subprocess.run([vm / 'sdk/bin/x86_64-unknown-tunix-cc', '-O2',
                    ROOT / 'tests/toolchain/build-user.c', '-o', runner], check=True)
    files = [(args.script, 'usr/share/native-build.sh', 0o644)]
    if not (args.overlay / 'lib/libc.so.1').exists():
        files.append((vm / 'userspace/libc.so.1', 'lib/libc.so.1'))
    network = args.script.stem == 'network'
    with tempfile.TemporaryDirectory(dir=vm) as temp, ExitStack() as stack:
        disk = Path(temp) / 'root.img'
        if network:
            from wire import host_peer
            # The disposable test root and the browser test profile trust
            # the same local issuer. Never modify a package's CA bundle.
            (args.overlay / 'etc/ssl/certs').mkdir(exist_ok=True, parents=True)
            for directory in ('etc', 'etc/ssl', 'etc/ssl/certs'):
                (args.overlay / directory).chmod(0o755)
            files.extend(stack.enter_context(host_peer(Path(temp), runner)))
        else:
            files.append((runner, 'usr/bin/native-build'))
        root_image.create(disk, vm / 'userspace', 'busybox', login='autologin',
                          network='user' if network else 'isolated',
                          packages=args.overlay, fixture_files=files,
                          workload_mb=args.workload_mib)
        subprocess.run([
            sys.executable, ROOT / 'tools/ahci_test.py', '--profile', 'root',
            '--shell', '--shell-kind', 'busybox', '--one-disk',
            *(sdk_benchmark_args(args.cpus) if args.script.stem == 'benchmark' else ['--sdk-smoke']),
            '--native-product', 'firefox', '--build-cpus', str(args.cpus),
            *(['--nic', '--httpget-nic', 'virtio'] if network else []),
            '--memory-mib', '8192', '--vendor', args.vendor, '--root-source', disk,
            '--executables', vm / 'userspace',
            '--disk', vm / 'images' / ('tunix-uefi.img' if args.uefi else 'tunix.img'),
            '--output', args.output or (vm / args.script.stem), *(['--uefi'] if args.uefi else []),
        ], check=True)


if __name__ == '__main__':
    run()
