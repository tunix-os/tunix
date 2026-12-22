#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Run upstream D-Bus applications in an isolated, disk-booted Tunix guest."""
import argparse
import json
from pathlib import Path
import subprocess
import sys
import tempfile

import root_image


def exercise(qmp, serial):
    from httpget_fixture import guest_command
    output = guest_command(qmp, serial, 'sh /tmp/check-dbus', 'dbus: guest checks passed')
    print(output)
    print('PASS: D-Bus guest checks')


def parse_benchmark(output):
    rows = []
    for line in output.splitlines():
        if not line.startswith(('dbus-perf ', 'dbus-links ')):
            continue
        tag, mode, *fields = line.split()
        test = fields.pop(0) if tag == 'dbus-perf' else 'links'
        rows.append(dict(mode=mode, test=test, **{
            k: int(v) for k, v in (field.split('=') for field in fields)
        }))
    return rows


# Keep the sizes in sync with tests/ports/dbus/client/bench.c. These are
# workload sizes. A missing or repeated row must never look like an improvement.
WORKLOAD = {
    'active': [4096], 'sync': [2048], 'async64': [4096], 'large': [64],
    'rights': [128], 'fanout8': [128], 'fanout32': [128], 'backlog': [256],
    'loaded': [256] * 3, 'after': [128] * 3,
    **{test: [128, 2048, 2048] for test in ('links', 'connect', 'idle', 'close')},
}


SWEEP = {f'echo{1 << shift}': [1024] for shift in range(19)}


def validate_run(samples, mode, workload=WORKLOAD):
    """Require the same complete workload on every platform, in either order."""
    for test, expected in workload.items():
        if [r['n'] for r in samples if r['test'] == test] != expected:
            raise RuntimeError(f'{mode}: incomplete {test} test')
    profiled = any('sys' in row for row in samples)
    for row in samples:
        test = row['test']
        if row['mode'] != mode or test not in workload:
            raise RuntimeError(f'{mode}: unexpected sample: {row}')
        if test == 'links':
            if row['active'] != (row['n'] if mode == 'direct' else 0):
                raise RuntimeError(f'{mode}: unexpected enrollment: {row}')
            continue
        if profiled and 'sys' not in row:
            raise RuntimeError(f'{mode}: missing syscall counts: {row}')
        # Only this warmed, single-threaded peer control excludes every
        # reason to park or wake. A routed call can legitimately do both.
        if profiled and test == 'active' and mode in ('direct', 'mediated'):
            if (row['sys'] == 0) != (mode == 'direct'):
                raise RuntimeError(f'{mode}: unexpected active peer syscall count: {row}')
        if row['ns'] <= 0:
            raise RuntimeError(f'{mode}: invalid duration: {row}')
        if test not in ('active', 'idle', 'connect', 'close'):
            if not (0 < row['p50'] <= row['p95'] <= row['p99'] <= row['max']):
                raise RuntimeError(f'{mode}: invalid distribution: {row}')
        if mode == 'mediated' and any(row.get(k) for k in ('kicks', 'tx', 'rx')):
            raise RuntimeError(f'unexpected direct I/O: {row}')
        if mode == 'direct' and (test in SWEEP or test in ('active', 'sync', 'async64', 'large')):
            if not (row['tx'] and row['rx']):
                raise RuntimeError(f'missing direct I/O: {row}')


def measure(qmp, serial, output, sweep=False):
    from httpget_fixture import guest_command
    text = guest_command(qmp, serial, 'sh /tmp/check-dbus', 'dbus: benchmark complete', timeout=300)
    rows = parse_benchmark(text)
    # Save incomplete observations too. An unexpected fallback is a failed
    # qualification run even when delivery and all payload checks succeeded.
    (output / 'samples.json').write_text(json.dumps(rows, indent=2) + '\n')
    for mode in ('direct', 'mediated'):
        samples = [row for row in rows if row['mode'] == mode]
        validate_run(samples, mode, SWEEP if sweep else WORKLOAD)
        for line in text.splitlines():
            if line.startswith(('dbus-perf ' + mode, 'dbus-links ' + mode)):
                print(line)
    print('PASS: D-Bus transport and pressure matrix')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--uefi', action='store_true')
    parser.add_argument('--packages', type=Path)
    parser.add_argument('--benchmark', action='store_true')
    parser.add_argument('--sweep', action='store_true')
    parser.add_argument('--reverse', action='store_true')
    parser.add_argument('--vcpu-pins', default='1,2')
    parser.add_argument('--helper-cpus', default='0,8,16,24')
    parser.add_argument('--vendor', choices=('amd', 'intel'), required=True)
    parser.add_argument('--transport', choices=('ahci', 'nvme'), required=True)
    args = parser.parse_args()
    boot = args.build_dir / 'busybox-root'
    with tempfile.TemporaryDirectory(prefix='dbus-', dir=args.build_dir) as tmp:
        root = Path(tmp) / 'root.img'
        check = Path('tests/ports/dbus/qualify.sh')
        results = 'dbus-uefi-results' if args.uefi else 'dbus-results'
        extra = []
        if args.benchmark:
            tests = ['dbus-run-session -- dbus-bench direct',
                     'DBUS_TUNIX_MEDIATED=1 dbus-run-session -- dbus-bench mediated']
            if args.reverse:
                tests.reverse()
            if args.sweep:
                tests.insert(0, 'export DBUS_BENCH_SWEEP=1')
            check = Path(tmp) / 'bench.sh'
            check.write_text('\n'.join(['set -e', 'export PATH=/usr/bin:/bin:/usr/sbin:/sbin',
                                        *tests, "echo 'dbus: benchmark complete'", '']))
            results = 'dbus-' + args.vcpu_pins.replace(',', '-') + ('-reverse' if args.reverse else '')
            extra = ['--dbus-benchmark', '--vcpu-pins', args.vcpu_pins, '--helper-cpus', args.helper_cpus]
            if args.sweep:
                results += '-sweep'
                extra.append('--dbus-sweep')
        root_image.create(root, boot / 'userspace', 'busybox', login='autologin',
                          size_mb=512, packages=args.packages or args.build_dir / 'ports-root',
                          fixture_files=[(str(check), 'tmp/check-dbus')])
        subprocess.run([sys.executable, 'tools/ahci_test.py', '--profile', 'root', '--shell',
                        '--shell-kind', 'busybox', '--one-disk', '--dbus',
                        '--vendor', args.vendor, '--transport', args.transport,
                        '--executables', boot / 'userspace', '--root-source', root,
                        '--disk', boot / ('images/tunix-uefi.img' if args.uefi else 'images/tunix.img'),
                        '--output', boot / results, *extra,
                        *(['--uefi'] if args.uefi else [])], check=True)


if __name__ == '__main__':
    main()
