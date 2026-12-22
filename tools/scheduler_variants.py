#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Compare scheduler images sequentially with rotated variant and LLC layout order."""
from qemu_platform import GUEST_MEMORY_MIB
import argparse
import hashlib
import json
from pathlib import Path
import re
import statistics
import subprocess
import sys

from qemu_affinity import host_topology, plan

ROOT = Path(__file__).resolve().parent.parent


def digest(path):
    return hashlib.sha256(path.read_bytes()).hexdigest()


def main():
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument('--variant', nargs=4, action='append', required=True,
                        metavar=('LABEL', 'POLICY', 'PROTECT_NS', 'DISK'))
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--cpus', type=int, default=2)
    parser.add_argument('--repeats', type=int, default=3)
    parser.add_argument('--memory', default=f"{GUEST_MEMORY_MIB}M")
    parser.add_argument('--smt', action='store_true')
    args = parser.parse_args()
    if args.repeats < 2 or args.output.exists():
        parser.error('require at least two repetitions and a new output directory')
    variants = []
    for label, policy, protection, disk in args.variant:
        if not re.fullmatch(r'[a-zA-Z0-9_-]+', label) or policy not in ('fifo', 'eevdf-local', 'eevdf-llc', 'eevdf-shared'):
            parser.error('invalid label or policy')
        if not protection.isdigit() or not 0 <= int(protection) <= 1000000000:
            parser.error('invalid protection interval')
        if policy == 'fifo' and int(protection):
            parser.error('FIFO does not use dispatch protection')
        path = Path(disk).resolve()
        if not path.is_file() or any(v['label'] == label for v in variants):
            parser.error('missing image or duplicate label')
        variants.append(dict(label=label, policy=policy, protect_ns=int(protection),
                             disk=str(path), image_sha256=digest(path)))
    host = host_topology()
    profiles = dict(same_llc=plan(host, args.cpus, 1, args.smt),
                    split_llc=plan(host, args.cpus, 2, args.smt))
    args.output.mkdir(parents=True)
    manifest = dict(variants=variants, profiles=profiles, host=host, runs=[], completed=False,
                    note='Sequential KVM runs; variant order rotates and layout order alternates. '
                         'Host frequency/activity remain uncontrolled. No pooled quantiles.')

    def save():
        (args.output/'manifest.json').write_text(json.dumps(manifest, indent=2)+'\n')

    save()
    for repetition in range(args.repeats):
        layouts = list(profiles) if repetition % 2 == 0 else list(reversed(profiles))
        for profile in layouts:
            assignment = profiles[profile]
            order = variants[repetition % len(variants):] + variants[:repetition % len(variants)]
            for variant in order:
                if digest(Path(variant['disk'])) != variant['image_sha256']:
                    raise RuntimeError('variant image changed during experiment')
                directory = args.output/f'{repetition}-{profile}-{variant["label"]}'
                command = [sys.executable, str(ROOT/'tools/scheduler_benchmark.py'),
                           '--disk', variant['disk'], '--output', str(directory),
                           '--cpus', str(args.cpus), '--topology', assignment['topology'],
                           '--vcpu-cpus', ','.join(map(str, assignment['vcpu_cpus'])),
                           '--helper-cpus', ','.join(map(str, assignment['helper_cpus'])),
                           '--policy', variant['policy'], '--protect-ns', str(variant['protect_ns']),
                           '--memory', args.memory]
                print(directory.name, flush=True)
                result = subprocess.run(command, capture_output=True, text=True)
                directory.mkdir(exist_ok=True)
                (directory/'runner.log').write_text(result.stdout+result.stderr)
                manifest['runs'].append(dict(label=variant['label'], profile=profile,
                                             repetition=repetition, directory=directory.name,
                                             command=command, returncode=result.returncode))
                save()
                if result.returncode:
                    raise RuntimeError(f'benchmark failed: {directory}/runner.log')
    summary = []
    for variant in variants:
        for profile in profiles:
            data = [json.loads((args.output/r['directory']/'results.json').read_text())
                    for r in manifest['runs'] if r['label'] == variant['label'] and r['profile'] == profile]
            for name in sorted({r['name'] for r in data[0]['summary']}):
                samples = [r for run in data for r in run['summary'] if r['name'] == name]
                if len(samples) != args.repeats * 3:
                    raise RuntimeError('missing workload summaries')
                row = dict(label=variant['label'], profile=profile, name=name)
                for metric in ('total_ops', 'ready_max_ns', 'migrations', 'cross_llc',
                               'handoff_p50_ns', 'handoff_p99_ns', 'handoff_max_ns'):
                    if metric in samples[0]:
                        values = [r[metric] for r in samples]
                        row[metric] = dict(median=statistics.median(values),
                                           min=min(values), max=max(values), samples=values)
                summary.append(row)
    (args.output/'summary.json').write_text(json.dumps(summary, indent=2)+'\n')
    manifest['completed'] = True
    save()
    print(f'PASS: {len(manifest["runs"])} verified sequential variant runs: {args.output}')


if __name__ == '__main__':
    main()
