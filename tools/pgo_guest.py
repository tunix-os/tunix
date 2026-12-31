# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Run a target workload in a disposable Tunix VM."""

import os
from pathlib import Path
import subprocess
import sys
import tempfile

from feedback import GUEST, merge
from qemu_affinity import sdk_benchmark_args

ROOT = Path(__file__).resolve().parents[1]


def extract(raw, output):
    """Publish only a complete set of GCC counter files."""
    output = Path(output).absolute()
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as scratch:
        result = subprocess.run(['debugfs', '-R', f'rdump {GUEST} .', str(raw)],
                                cwd=scratch, env=dict(os.environ, LC_ALL='C'),
                                check=True, capture_output=True, text=True)
        counters = Path(scratch) / Path(GUEST).name
        # A desktop seat runs as guest root. An unprivileged host cannot
        # reproduce those owners. Accept only that specific metadata warning.
        ignored = ('debugfs ', 'dump_file: Operation not permitted while changing ownership of ',
                   'rdump: Operation not permitted while changing ownership of ')
        if (any(not line.startswith(ignored) for line in result.stderr.splitlines())
                or counters.is_symlink() or not counters.is_dir() or not any(counters.iterdir())):
            raise ValueError('missing or incomplete GCC profile data: ' + result.stderr)
        merge(counters, output, os.environ.get('TUNIX_GCOV_TOOL', 'gcov-tool'))


def run(vm, overlay, script, output, *, vendor, profiles=None, cpus=4, gcov=None,
        uefi=False, mib=512, egl=False, benchmark=False):
    """Drive a checked user workload. The trainer and the kernel stay uninstrumented."""
    if benchmark and profiles:
        raise ValueError('profile collection and timing must run separately')
    import root_image
    vm = Path(vm).resolve()
    output = Path(output).resolve()
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output) as scratch:
        root = Path(scratch)
        workload = root / 'train.sh'
        preamble = '#!/bin/sh\nset -eu\numask 077\nmkdir ' + GUEST + '\n'
        if egl:
            # Match test-qt6's live physical login and QMP keyboard handshake.
            # The ordinary-account runner intentionally has no seat authority.
            uefi, cpus = True, 2
            boot = root / 'training-uefi.img'
            subprocess.run([sys.executable, ROOT / 'tools/make_uefi.py', '--kernel',
                            vm / 'kernel/tunix.elf', '--output', boot, '--virtio-gpu'], check=True)
            workload.write_text(preamble + script + '\necho "pgo Tunix qualification passed"\n')
            files = [(workload, 'usr/bin/test-pgo', 0o755)]
        else:
            boot = vm / 'images' / ('tunix-uefi.img' if uefi else 'tunix.img')
            runner = root / 'native-build'
            subprocess.run([vm / 'sdk/bin/x86_64-unknown-tunix-cc', '-O2',
                            ROOT / 'tests/toolchain/build-user.c', '-o', runner], check=True)
            workload.write_text(preamble + script + '\necho "Tunix optimization workload passed"\n')
            files = [(workload, 'usr/share/native-build.sh', 0o644), (runner, 'usr/bin/native-build')]
        if not (overlay / 'lib/libc.so.1').exists():
            files.append((vm / 'userspace/libc.so.1', 'lib/libc.so.1'))
        disk = root / 'root.img'
        root_image.create(disk, vm / 'userspace', 'busybox', login='autologin', network='isolated',
                          packages=overlay, fixture_files=files, workload_mb=mib)
        subprocess.run([
            sys.executable, '-B', ROOT / 'tools/ahci_test.py', '--profile', 'root',
            '--shell', '--shell-kind', 'busybox', '--one-disk',
            *(sdk_benchmark_args(cpus) if benchmark else ['--sdk-smoke']),
            '--native-product', 'pgo-egl' if egl else 'pgo', '--build-cpus', str(cpus),
            '--memory-mib', '8192', '--vendor', vendor, '--root-source', disk,
            '--executables', vm / 'userspace',
            '--disk', boot,
            '--output', output, *(['--uefi'] if uefi else []),
            *(['--collect-profiles', profiles] if profiles else []),
        ], check=True, env=dict(os.environ, TUNIX_GCOV_TOOL=str(gcov)) if gcov else None)


if __name__ == '__main__':
    import argparse

    parser = argparse.ArgumentParser(description='Run an ordinary-account optimization check')
    parser.add_argument('vm', type=Path)
    parser.add_argument('overlay', type=Path)
    parser.add_argument('script', type=Path)
    parser.add_argument('output', type=Path)
    parser.add_argument('--cpus', type=int, required=True)
    parser.add_argument('--vendor', choices=('amd', 'intel'), required=True)
    args = parser.parse_args()
    run(args.vm, args.overlay, args.script.read_text(), args.output,
        cpus=args.cpus, vendor=args.vendor)
