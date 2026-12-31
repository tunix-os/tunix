#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Summarize raw guest batch wall time and compare like-for-like graphics operations."""

from collections import defaultdict
from pathlib import Path
import re
import statistics
import sys

# Match the timed passes in tests/mesa/throughput.h. Reject a truncated
# reference even when both files ended at the same sample number.
WORKLOADS = {'finish', 'flush', 'draw', 'fill', 'upload', 'readback', 'mixed'}
TIMED_PASSES = 11


def load(path):
    """Read one complete guest run, grouped by workload, batch size and viewport."""
    data = defaultdict(list)
    for name, sample, count, size, duration, cpu in re.findall(
            r'^mesa timing workload=(\w+) sample=(\d+) count=(\d+) size=(\d+) ns=(\d+) cpu_ns=(\d+)',
            path.read_text(errors='replace'), re.M):
        key = name, int(count), int(size)
        if not int(count) or not int(size) or int(sample) != len(data[key]) + 1 or not int(duration):
            raise ValueError(f'invalid measurement {name} in {path}')
        data[key].append((int(duration) / int(count), int(cpu) / int(count)))
    if len(data) != len(WORKLOADS) or {k[0] for k in data} != WORKLOADS:
        raise ValueError(f'missing or inconsistent graphics workloads in {path}')
    if any(len(samples) != TIMED_PASSES for samples in data.values()):
        raise ValueError(f'incomplete graphics timings in {path}')
    return data


def submissions(path):
    """Tunix-only control comparison. The Linux guest runs the GL workloads."""
    data = defaultdict(list)
    for batch, sample, count, elapsed, cpu in re.findall(
            r'^render NOP batch=(\d+) sample=(\d+) count=(\d+) ns=(\d+) cpu_ns=(\d+)',
            path.read_text(errors='replace'), re.M):
        values = data[int(batch)]
        if not int(count) or int(sample) != len(values) + 1 or not int(elapsed):
            raise ValueError(f'invalid render transport sample in {path}')
        values.append((int(elapsed) / int(count), int(cpu) / int(count)))
    if data and (set(data) != {0, 1, 4, 32, 128} or any(len(v) != 5 for v in data.values())):
        raise ValueError(f'incomplete render transport comparison in {path}')
    return data


def profiles(path):
    """Return both real EGL profiles. Never time silent fallback as VirGL."""
    rows = re.findall(r'^VA (GL|GLES) version=(.+?) shading=.*? renderer=(.+)$',
                      path.read_text(errors='replace'), re.M)
    if sorted(api for api, _, _ in rows) != ['GL', 'GLES']:
        raise ValueError(f'missing or repeated context probes in {path}')
    if any(not renderer.startswith('virgl') for _, _, renderer in rows):
        raise ValueError(f'expected VirGL for both contexts in {path}')
    return {api: (version, renderer) for api, version, renderer in rows}


def show(paths):
    reports = [load(path) for path in paths]
    actual = profiles(paths[0])
    for api, (version, renderer) in actual.items():
        print(f'{api}: {version} on {renderer}')
    if len(paths) > 1:
        reference = profiles(paths[1])
        for api, (version, renderer) in reference.items():
            if actual[api] != (version, renderer):
                print(f'Warning: reference {api} used {version} on {renderer}', file=sys.stderr)
    for row in reports:
        if row.keys() != reports[0].keys():
            raise ValueError('workloads must match in size and operation count')
    for width, rows in submissions(paths[0]).items():
        transport = f'queue x{width}' if width else 'packet'
        wall, cpu = map(statistics.median, zip(*rows))
        print(f'NOP {transport:<10} wall {wall / 1000:.3f} us/op, app CPU {cpu / 1000:.3f} us/op')
    for (name, n, size), samples in reports[0].items():
        med = statistics.median(t[0] for t in samples)
        cpu = statistics.median(t[1] for t in samples)
        speed = (f' {4 * size * size / 2**20 * 1e9 / med:.1f} MiB/s'
                 if name in ('upload', 'readback') else '')
        relative = ''
        if len(reports) > 1:
            ref = statistics.median(t[0] for t in reports[1][name, n, size])
            relative = f' vs {ref / 1000:.3f} us ({med / ref:.2f}x time)'
        print(f'{name:<9} wall {med / 1000:.3f} us/op, app CPU {cpu / 1000:.3f} us/op'
              f'{speed}{relative}')


if __name__ == '__main__':
    if len(sys.argv) not in (2, 3):
        sys.exit('usage: stats.py TARGET_LOG [REFERENCE_LOG]')
    show([Path(p) for p in sys.argv[1:]])
