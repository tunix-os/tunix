#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Sequential, interleaved dependency screening over explicit host placements.

No builds run here. Every child must pass the normal hardware/affinity gates.
Results describe the configured AUTO demo, including its explicit warmup count.
"""
import argparse
import hashlib
import json
from pathlib import Path
import statistics
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--placement', action='append', required=True, help='name:cpu,cpu')
    parser.add_argument('--helper-cpus', required=True)
    parser.add_argument('--require-backend', choices=('mwaitx', 'waitpkg'), required=True)
    parser.add_argument('--cpu', default='host,migratable=off')
    parser.add_argument('--cpu-pm', action='store_true')
    parser.add_argument('--rounds', type=int, default=3)
    args = parser.parse_args()
    placements = []
    for item in args.placement:
        name, cpus = item.split(':', 1)
        if not name or any(c not in 'abcdefghijklmnopqrstuvwxyz0123456789-' for c in name):
            parser.error('placement names must contain lowercase letters, digits or hyphens')
        numbers = cpus.split(',')
        if len(numbers) != 2 or not all(n.isdecimal() for n in numbers) or int(numbers[0]) == int(numbers[1]):
            parser.error('each placement requires two distinct host CPUs')
        placements.append((name, cpus))
    if len(set(name for name, _ in placements)) != len(placements) or not 1 <= args.rounds <= 20:
        parser.error('duplicate placement name or rounds outside 1..20')
    args.output.mkdir(parents=True, exist_ok=False)
    digest = hashlib.sha256(args.disk.read_bytes()).hexdigest()
    (args.output / 'topology.json').write_text(subprocess.check_output(
        ['lscpu', '-J', '-e=CPU,CORE,SOCKET,CACHE'], text=True))
    evidence = {name: [] for name, _ in placements}
    order = []
    workload = None
    for round_ in range(args.rounds):
        # Rotate the first placement each round to reduce fixed-order bias.
        for offset in range(len(placements)):
            name, cpus = placements[(round_ + offset) % len(placements)]
            destination = args.output / f'{name}-{round_ + 1}'
            command = [sys.executable, str(ROOT / 'tools/service_benchmark.py'), '--dependency',
                       '--disk', str(args.disk.resolve()), '--output', str(destination.resolve()),
                       '--vcpu-cpus', cpus, '--helper-cpus', args.helper_cpus,
                       '--require-backend', args.require_backend, '--cpu', args.cpu]
            if args.cpu_pm:
                command.append('--cpu-pm')
            print(f'Running {name}, round {round_ + 1}', flush=True)
            result = subprocess.run(command, capture_output=True, text=True)
            (args.output / f'{name}-{round_ + 1}.log').write_text(result.stdout + result.stderr)
            if result.returncode:
                raise SystemExit(f'Failed {destination}; retained diagnostics, no summary')
            data = json.loads((destination / 'results.json').read_text())
            if (data['metadata']['image_sha256'] != digest or
                    hashlib.sha256(args.disk.read_bytes()).hexdigest() != digest or
                    not data['metadata']['affinity']['verified']):
                raise SystemExit('image changed or affinity was not verified; no summary')
            current_workload = {key: data['config'][key] for key in ('warmup', 'measured')}
            if workload is not None and workload != current_workload:
                raise SystemExit('workload changed; no summary')
            workload = current_workload
            evidence[name].append(data['results'][0])
            order.append(destination.name)
    summary = {}
    for name, records in evidence.items():
        summary[name] = {}
        for group, phases in [('queue', ('queue', 'publish')), ('timing', ('wait', 'retire'))]:
            for phase in phases:
                means = [r[group][phase + '_ns'] / r[group]['samples'] for r in records]
                summary[name][phase] = dict(mean_ns_min=min(means), mean_ns_max=max(means),
                                             median_of_run_means_ns=statistics.median(means))
    (args.output / 'summary.json').write_text(json.dumps(dict(
        image_sha256=digest, order=order, rounds=args.rounds, results=summary,
        config=workload,
        note='AUTO whole-chain screening; warmup specified in config, mixed payloads; not request percentiles '
             'or scheduler wake-to-run. Host placement does not isolate unrelated work.'), indent=2) + '\n')
    print(json.dumps(summary, indent=2))


if __name__ == '__main__':
    main()
