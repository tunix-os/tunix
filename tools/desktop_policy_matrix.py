#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Run desktop policy trials sequentially against prebuilt, disposable guest roots."""
import argparse
import json
import os
from pathlib import Path
import subprocess
import sys

from qemu_affinity import host_topology

ROOT = Path(__file__).resolve().parents[1]
# The names specify a change from stock, so independent experiments also test
# what their combination does. Every run writes every knob before its workload.
POLICIES = {
    'stock': {},
    'short': {'short_bursts': 1},
    'reuse': {'wake_defer_ns': 50000},
    'scoped': {'input_wakeup': 1},
    'grouped': {},
    '1ms': {'request_ns': 1000000},
    'short-reuse': {'short_bursts': 1, 'wake_defer_ns': 50000},
    'grouped-short': {'short_bursts': 1},
    'grouped-scoped': {'input_wakeup': 1},
}
STOCK = {'request_ns': 5000000, 'short_bursts': 0, 'wake_defer_ns': 0, 'input_wakeup': 0}


def run(command, output, env):
    output.mkdir(parents=True, exist_ok=False)
    with (output / 'runner.log').open('w') as log:
        proc = subprocess.run(command, cwd=ROOT, env=env, stdout=log, stderr=subprocess.STDOUT)
    if proc.returncode:
        raise RuntimeError(f'{output}: exit {proc.returncode}, see runner.log')


def tunix_command(args, policy, cpus, output):
    image = args.grouped if policy.startswith('grouped') else args.flat
    settings = STOCK | POLICIES[policy]
    cmd = [sys.executable, 'tools/ahci_test.py', '--profile', 'root', '--shell',
           '--shell-kind', 'busybox', '--one-disk', '--login-fixture', '--wayland-login',
           '--tvvt-native', 'egl', '--tvvt-native-panel', 'quickshell', '--tvvt-native-latency',
           '--uefi', '--vendor', args.vendor, '--vcpu-pins', cpus, '--helper-cpus', args.helpers,
           '--root-source', str(image / 'root.img'),
           '--disk', str(image / 'images/tvvt-native.img'), '--executables', str(args.executables),
           '--output', str(output)]
    for name, value in settings.items():
        cmd += ['--sysctl', f'kern.sched.{name}={value}']
    if args.sync_present:
        cmd += ['--tvvt-sync-present']
    if args.workload == 'geany':
        return cmd + ['--tvvt-w9-load', 'idle', '--tvvt-geany', 'compile-32',
                      '--tvvt-interactive-samples', '1']
    if args.workload == 'doom':
        return cmd + ['--tvvt-w9-load', 'cpu', '--tvvt-doom', 'cpu',
                      '--tvvt-interactive-samples', str(args.samples)]
    cmd += ['--tvvt-key-latency', 'paced', '--key-seed', str(args.seed),
            '--tvvt-interactive-samples', str(args.samples)]
    for load in args.load:
        cmd += ['--tvvt-w9-load', load]
    if args.pointer:
        cmd += ['--tvvt-key-pointer']
    if args.trace:
        cmd += ['--tvvt-w9-trace']
    return cmd


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('--flat', type=Path, default=Path('build/p9/image-0'))
    parser.add_argument('--grouped', type=Path, default=Path('build/p9/image-1'))
    parser.add_argument('--executables', type=Path, default=Path('build/wayland-keys/userspace'))
    parser.add_argument('--placement', nargs='+', required=True, metavar='NAME:CPU,CPU')
    parser.add_argument('--helpers', default='0,8,16,24')
    parser.add_argument('--vendor', choices=('amd', 'intel'), default='amd')
    parser.add_argument('--policy', nargs='+', choices=tuple(POLICIES), default=['stock'])
    parser.add_argument('--workload', choices=('keys', 'geany', 'doom'), default='keys')
    parser.add_argument('--load', nargs='+', choices=('idle', 'cpu', 'io', 'gpu', 'glmark'),
                        default=['idle', 'cpu', 'glmark'])
    parser.add_argument('--samples', type=int, default=192)
    parser.add_argument('--seed', type=int, default=271)
    parser.add_argument('--rounds', type=int, default=1)
    parser.add_argument('--pointer', action='store_true')
    parser.add_argument('--sync-present', action='store_true')
    parser.add_argument('--trace', action='store_true')
    parser.add_argument('--mesa-affinity-guard', type=Path,
                        help='host test library for split LLC placement')
    parser.add_argument('--linux', nargs=2, metavar=('KERNEL', 'INITRD'))
    args = parser.parse_args()
    if args.rounds < 1 or args.samples < 1:
        parser.error('rounds and samples must be positive')
    if args.linux and (args.workload != 'keys' or args.pointer or 'glmark' in args.load):
        parser.error('the Linux reference supports keyboard-only idle, cpu, io and gpu cases')
    placements = [item.split(':', maxsplit=1) for item in args.placement]
    if any(len(row) != 2 or not row[0].replace('-', '').isalnum() for row in placements):
        parser.error('expected NAME:CPU,CPU placements')
    args.output.mkdir(parents=True, exist_ok=False)
    (args.output / 'host.json').write_text(json.dumps(
        dict(topology=host_topology(), arguments=sys.argv[1:]), indent=2) + '\n')
    env = os.environ.copy()
    if args.mesa_affinity_guard:
        guard = args.mesa_affinity_guard.resolve(strict=True)
        env['TUNIX_TEST_MESA_AFFINITY_GUARD'] = str(guard)
    for round_ in range(args.rounds):
        policies = args.policy if round_ % 2 == 0 else args.policy[::-1]
        for name, cpus in placements:
            if args.linux:
                for load in args.load:
                    output = args.output / name / f'linux-{load}-{round_ + 1}'
                    print(output, flush=True)
                    run([sys.executable, 'tools/wayland_linux_latency.py', *args.linux, str(output),
                         '--vendor', args.vendor, '--pins', cpus, '--helpers', args.helpers, '--match-topology',
                         '--keys', 'paced', '--load', load, '--samples', str(args.samples),
                         '--seed', str(args.seed)], output, env)
                continue
            for policy in policies:
                output = args.output / name / f'{policy}-{round_ + 1}'
                print(output, flush=True)
                run(tunix_command(args, policy, cpus, output), output, env)


if __name__ == '__main__':
    main()
