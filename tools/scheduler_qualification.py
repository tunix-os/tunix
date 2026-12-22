#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Sequential functional scheduler matrix; timing is not a performance measurement."""
from qemu_platform import GUEST_MEMORY_MIB
import argparse
import json
from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent


def main():
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument('--policy', choices=('eevdf', 'eevdf-shared', 'fifo'), default='eevdf')
    parser.add_argument('--output', type=Path, required=True)
    args = parser.parse_args()
    args.output = args.output.resolve()
    if args.output.exists():
        parser.error('output exists; preserve previous qualification logs')
    args.output.mkdir(parents=True)
    cpu = 'host,migratable=off,enforce=on'
    if 'AuthenticAMD' in Path('/proc/cpuinfo').read_text():
        cpu += ',topoext=on'
    profiles = [
        ('native', {}, [(1, '1,sockets=1,cores=1,threads=1'),
                        (4, '4,sockets=1,cores=4,threads=1'),
                        (16, '16,sockets=1,dies=2,cores=8,threads=1'),
                        (32, '32,sockets=1,dies=2,cores=8,threads=2'),
                        (6, '6,sockets=2,cores=3,threads=1')]),
        ('group', {'SCHED_GROUP_LLC': 1}, [(4, '4,sockets=1,dies=2,cores=2,threads=1')]),
        ('reference', {'FORCE_REFERENCE_CLOCK': 1, 'FORCE_XAPIC': 1,
                       'FORCE_COUNTDOWN': 1, 'MONITOR_IDLE': 0},
         [(4, '4,sockets=1,cores=4,threads=1')]),
        ('xsavec', {'FORCE_XSAVEC': 1}, [(4, '4,sockets=1,cores=2,threads=2')]),
        ('production', {'SELF_TESTS': 0, 'SCHED_DEBUG': 0, 'LOG_LEVEL': 0},
         [(4, '4,sockets=1,dies=2,cores=2,threads=1')]),
    ]
    manifest = dict(policy=args.policy, completed=False, runs=[],
                    note='Sequential unpinned KVM functional coverage, not host residency or performance.')

    def run(label, command):
        print(label, flush=True)
        with (args.output / (label + '.log')).open('w') as log:
            result = subprocess.run(command, cwd=ROOT, stdout=log, stderr=subprocess.STDOUT)
        manifest['runs'].append(dict(label=label, command=command, returncode=result.returncode))
        (args.output / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
        if result.returncode:
            raise SystemExit(f'FAIL: {args.output / (label + ".log")}')

    for name, overrides, boots in profiles:
        build = args.output / name
        config = dict(BASH=0, SCHED_POLICY=args.policy, SELF_TESTS=1, SCHED_DEBUG=1, PERF_TESTS=0,
                      SCHED_BENCHMARK=0, SCHED_EXTENDED=0, SCHED_GROUP_LLC=0, SCHED_TOPOLOGY=1)
        config.update(overrides)
        run(name + '-build', ['make', '-j4', 'disk', 'check-gpr', f'BUILD_DIR={build}',
                             *(f'{key}={value}' for key, value in config.items())])
        for count, topology in boots:
            command = [sys.executable, str(ROOT / 'tools/smoke.py'), '--disk',
                       str(build / 'images/tunix.img'), '--cpus', str(count),
                       '--topology', topology, '--cpu', cpu, '--cpu-pm', '--memory', f"{GUEST_MEMORY_MIB}M",
                       '--timeout', '180', '--expect', 'keytest: ready>',
                       '--require', 'Hello world from userspace (ring 3)!']
            if name != 'production':
                command += ['--require', 'tunix: userspace process and IRQ tests passed',
                            '--require', f'CET/PKU enabled on all CPUs={count}']
            if name == 'reference':
                command += ['--require', 'common source=reference']
            if name == 'xsavec':
                command += ['--require', 'save=XSAVEC']
            run(f'{name}-{count}', command)
    manifest['completed'] = True
    (args.output / 'manifest.json').write_text(json.dumps(manifest, indent=2) + '\n')
    print(f'PASS: {args.policy} scheduler qualification: {args.output}')


if __name__ == '__main__':
    main()
