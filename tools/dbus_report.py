#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Summarize one placement of Tunix and optional Linux D-Bus runs as Markdown."""
import argparse
from collections import defaultdict
import json
from pathlib import Path
from statistics import median

from dbus_fixture import SWEEP, WORKLOAD, validate_run


def metrics(rows):
    """Reduce one run before taking medians. Rates and sums need paired observations."""
    by_test = defaultdict(list)
    for row in rows:
        by_test[row['test']].append(row)
    active, sync, burst = (by_test[name][0] for name in ('active', 'sync', 'async64'))

    def total(sample, key):
        return sum(sample[prefix + key] for prefix in ('', 'b_', 'e_')) / sample['n']

    def mib(sample):
        return sample['rss'] / (1024 * 1024)

    result = {
        'Active peer signal, mean µs': active['ns'] / active['n'] / 1000,
        **{f'64 B echo {stat}, µs': sync[stat] / 1000 for stat in ('p50', 'p95', 'p99')},
        '64 B echo, total CPU µs/call':
            sum(sync[k] for k in ('app', 'echo', 'broker')) / sync['n'] / 1000,
        'Depth 64, thousands of calls/s': burst['n'] * 1e6 / burst['ns'],
    }
    for name, label in [('large', '256 KiB echo'), ('rights', 'Pipe FD'),
                        ('fanout8', '8 listeners'), ('fanout32', '32 listeners'),
                        ('backlog', 'Slow listener'), ('loaded', '2,048 idle peers, round 2')]:
        result[label + ' p50, µs'] = by_test[name][-1]['p50'] / 1000
    result.update({
        'Broker RSS at 128 peers, MiB': mib(by_test['idle'][0]),
        'Broker RSS at 2,048 peers, round 2, MiB': mib(by_test['idle'][-1]),
        'Broker RSS after teardown, MiB': mib(by_test['after'][-1]),
        'Broker CPU in three idle windows, ms': sum(r['broker'] for r in by_test['idle']) / 1e6,
    })
    if 'sys' in sync:
        result.update({
            'Active peer syscalls, total': active['sys'],
            'Syscalls per echo': total(sync, 'sys'),
            'I/O syscalls per echo': total(sync, 'io'),
            'Mediated bytes per echo': total(sync, 'copied'),
            'Wait calls per echo': total(sync, 'waits'),
            'Wake dispatches per echo': total(sync, 'wakes'),
            'Syscalls per call at depth 64': total(burst, 'sys'),
        })
    return result


def sweep_metrics(rows):
    by_name = {row['test']: row for row in rows}
    return {f'{name[4:]} B {stat}, µs': by_name[name][stat] / 1000
            for name in SWEEP for stat in ('p50', 'p95', 'p99')}


def summarize(paths, sweep=False):
    results = defaultdict(list)
    placements = set()
    for path in paths:
        if path.name == 'samples.json':
            affinity, = path.parent.glob('*.affinity.json')
            cpus = json.loads(affinity.read_text())['vcpu_cpus']
            modes = ('direct', 'mediated')
        elif path.name in ('linux-daemon.json', 'linux-broker.json'):
            cpus = json.loads(path.with_suffix('.affinity.json').read_text())['cpus']
            modes = (path.stem,)
        else:
            raise ValueError(f'unrecognized sample file {path}')
        placements.add(tuple(sorted(cpus)))
        rows = json.loads(path.read_text())
        if {r['mode'] for r in rows} != set(modes):
            raise ValueError(f'incomplete or mixed modes in {path}')
        for mode in modes:
            samples = [r for r in rows if r['mode'] == mode]
            validate_run(samples, mode, SWEEP if sweep else WORKLOAD)
            values = sweep_metrics(samples) if sweep else metrics(samples)
            runs = results[mode]
            if runs and values.keys() != runs[0].keys():
                raise ValueError('separate instrumented and production runs')
            runs.append(values)
    if len(placements) != 1:
        raise ValueError('compare one CPU placement at a time')
    modes = list(results.values())
    print('Host CPUs ' + ', '.join(map(str, placements.pop())) + '. Median of per-run metrics.\n')
    print('| Workload | ' + ' | '.join(f'{m} ({len(rs)})' for m, rs in results.items()) + ' |')
    print('| --- |' + ' ---: |' * len(modes))
    for label in dict.fromkeys(key for runs in modes for key in runs[0]):
        cells = [f'{median(v[label] for v in runs):.2f}' if label in runs[0] else '—'
                 for runs in modes]
        print('| ' + ' | '.join([label, *cells]) + ' |')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--sweep', action='store_true', help='compare payload sweeps')
    parser.add_argument('samples', nargs='+', type=Path,
                        help='samples.json, linux-daemon.json or linux-broker.json with their affinity reports')
    try:
        args = parser.parse_args()
        summarize(args.samples, args.sweep)
    except (OSError, ValueError, KeyError, RuntimeError) as error:
        parser.error(str(error))
