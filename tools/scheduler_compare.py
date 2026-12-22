#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Run interleaved, topology-pinned baselines for scheduler comparisons.

This runner measures the policy in the supplied image; it does not install a
scheduler or turn synthetic topology into evidence of physical cache behavior.
"""
from qemu_platform import GUEST_MEMORY_MIB
import argparse
import hashlib
import json
from pathlib import Path
import statistics
import subprocess
import sys

from qemu_affinity import host_topology, plan

ROOT = Path(__file__).resolve().parent.parent


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--cpus', type=int, default=2)
    parser.add_argument('--repeats', type=int, default=3)
    parser.add_argument('--label', help='image label; defaults to the expected policy')
    parser.add_argument('--policy', choices=('fifo', 'eevdf-local', 'eevdf-llc', 'eevdf-shared'), default='eevdf-llc')
    parser.add_argument('--protect-ns', type=int, help='default: 50000 for EEVDF, 0 for FIFO')
    parser.add_argument('--suite', choices=('ipc', 'scheduler'), default='ipc')
    parser.add_argument('--memory', default=f"{GUEST_MEMORY_MIB}M", help='guest RAM for the scheduler suite')
    parser.add_argument('--smt', action='store_true')
    args = parser.parse_args()
    if args.suite != 'scheduler' and args.memory != f"{GUEST_MEMORY_MIB}M":
        parser.error('--memory applies only to the scheduler suite')
    if args.protect_ns is None:
        args.protect_ns = 50000 if args.policy != 'fifo' else 0
    if args.label is None:
        args.label = args.policy
    if args.repeats < 2:
        parser.error('at least two repetitions are needed for interleaving')
    if args.output.exists():
        parser.error('output already exists; preserve previous measurements')
    rows = host_topology()
    profiles = dict(same_llc=plan(rows, args.cpus, 1, args.smt), split_llc=plan(rows, args.cpus, 2, args.smt))
    args.output.mkdir(parents=True)
    image_hash = digest(args.disk)
    manifest = dict(label=args.label, suite=args.suite, expected_policy=args.policy, protect_ns=args.protect_ns, image_sha256=image_hash, profiles=profiles, host=rows,
                    completed=False, runs=[],
                    note='Pinned KVM baseline; host activity and frequency are uncontrolled. '
                         'The supplied image determines scheduler policy, not --label.')
    manifest_path = args.output/'manifest.json'

    def save():
        manifest_path.write_text(json.dumps(manifest, indent=2)+'\n')

    save()
    for repetition in range(args.repeats):
        order = list(profiles) if repetition % 2 == 0 else list(reversed(profiles))
        for profile in order:
            assignment = profiles[profile]
            directory = args.output/f'{repetition}-{profile}'
            runner = 'scheduler_benchmark.py' if args.suite == 'scheduler' else 'ipc_benchmark.py'
            command = [sys.executable, str(ROOT/'tools'/runner),
                       '--disk', str(args.disk.resolve()), '--output', str(directory),
                       '--cpus', str(args.cpus), '--topology', assignment['topology'],
                       '--vcpu-cpus', ','.join(map(str, assignment['vcpu_cpus'])),
                       '--helper-cpus', ','.join(map(str, assignment['helper_cpus']))]
            if args.suite == 'scheduler':
                command += ['--policy', args.policy, '--protect-ns', str(args.protect_ns),
                            '--memory', args.memory]
            if digest(args.disk) != image_hash:
                raise RuntimeError('benchmark image changed between runs')
            print(f'{args.label} repeat={repetition} profile={profile} '
                  f'vcpus={assignment["vcpu_cpus"]}', flush=True)
            result = subprocess.run(command, capture_output=True, text=True)
            directory.mkdir(exist_ok=True)
            (directory/'runner.log').write_text(result.stdout + result.stderr)
            manifest['runs'].append(dict(profile=profile, repetition=repetition,
                                         directory=directory.name, command=command,
                                         returncode=result.returncode))
            save()
            if result.returncode:
                raise RuntimeError(f'benchmark failed: {directory}/runner.log')
            if digest(args.disk) != image_hash:
                raise RuntimeError('benchmark image changed during run')
    summary = []
    for profile in profiles:
        data = [json.loads((args.output/run['directory']/'results.json').read_text())
                for run in manifest['runs'] if run['profile'] == profile]
        if args.suite == 'scheduler':
            names = sorted({row['name'] for row in data[0]['summary']})
            for name in names:
                values = [row for run in data for row in run['summary'] if row['name'] == name]
                if len(values) != args.repeats * 3:
                    raise RuntimeError('missing scheduler workload summaries')
                item = dict(profile=profile, name=name)
                for metric in ('total_ops', 'ready_max_ns', 'migrations', 'cross_llc',
                               'handoff_p50_ns', 'handoff_p99_ns', 'handoff_max_ns'):
                    if metric not in values[0]:
                        continue
                    samples = [row[metric] for row in values]
                    item[metric] = dict(median=statistics.median(samples),
                                        min=min(samples), max=max(samples), samples=samples)
                summary.append(item)
            continue
        for key, metrics in (('results', ['median_roundtrip_ns', 'median_p99_ns']),
                             ('throughput', ['median_mib_s'])):
            for row in data[0][key]:
                identity = {k: row[k] for k in ('transport', 'domain', 'bytes') if k in row}
                values = []
                for run in data:
                    found = [entry for entry in run[key]
                             if all(entry.get(k) == v for k, v in identity.items())]
                    if len(found) != 1:
                        raise RuntimeError('workload identity mismatch')
                    values.append(found[0])
                item = dict(profile=profile, **identity)
                for metric in metrics:
                    samples = [entry[metric] for entry in values]
                    item[metric] = dict(median=statistics.median(samples),
                                        min=min(samples), max=max(samples), runs=samples)
                summary.append(item)
    (args.output/'summary.json').write_text(json.dumps(summary, indent=2)+'\n')
    manifest['completed'] = True
    save()
    print(f'PASS: {len(manifest["runs"])} pinned VM runs; results in {args.output}')


if __name__ == '__main__':
    main()
