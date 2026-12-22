#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Summarize stopped-guest storage diagnostics; never add overlapping wall times."""
import argparse
import collections
import json
from pathlib import Path

BANKS = {1: 'miscellaneous', 2: 'create', 3: 'create verified reads (two passes)',
         4: 'create read-only', 5: 'overwrite', 6: 'overwrite verified reads (two passes)',
         7: 'overwrite read-only', 8: 'accounting self-test'}

MIXED_BANKS = {**BANKS, 1: 'setup and verification', 2: 'random overwrite and sync',
               3: 'random read and verify', 4: 'mapped dirty and sync',
               5: '4 KiB durable appends', 6: 'create and rename/stat', 7: 'unlink',
               8: 'mapped read and verify'}


def summarize(path):
    data = json.loads(path.read_text())
    banks = MIXED_BANKS if data.get('workload') == 'mixed' else BANKS
    if data['invalid']:
        raise ValueError('invalid accounting samples')
    groups = collections.defaultdict(lambda: collections.defaultdict(int))
    for row in data['rows']:
        group = groups[row['bank'], row['phase']]
        for key in ('calls', 'bytes', 'wall_ns', 'cpu_ns', 'exclusive_wall_ns', 'exclusive_cpu_ns'):
            group[key] += row[key]
    print(f'# {path}')
    print('Inclusive times overlap nested scopes; exclusive times exclude their children.')
    print('Worker wall times overlap callers. CPU excludes IRQ and descheduled time.')
    print('Bytes are scope payload/capacity, not measured DRAM traffic; do not sum nested rows.')
    for bank in sorted({bank for bank, _ in groups}):
        print(f'\n{banks[bank]}: seconds, summed over CPUs')
        print(f'{"phase":22} {"calls":>10} {"GiB":>8} {"wall":>9} {"CPU":>9} {"selfCPU":>9}')
        for (_, phase), g in sorted(((k, v) for k, v in groups.items() if k[0] == bank),
                                    key=lambda kv: -kv[1]['exclusive_cpu_ns']):
            print(f'{phase:22} {g["calls"]:10} {g["bytes"] / (1 << 30):8.3f} '
                  f'{g["wall_ns"] / 1e9:9.4f} {g["cpu_ns"] / 1e9:9.4f} '
                  f'{g["exclusive_cpu_ns"] / 1e9:9.4f}')
        queues = [q for q in data['queues'] if q['bank'] == bank]
        for queue in sorted({q['queue'] for q in queues}):
            rows = [q for q in queues if q['queue'] == queue]
            count = sum(q['submissions'] for q in rows)
            print(f'queue {queue}: {count} submissions, '
                  f'{sum(q["bytes"] for q in rows) / count / 1024:.2f} KiB/command, '
                  f'depth mean={sum(q["depth_sum"] for q in rows) / count:.2f} '
                  f'peak={max(q["depth_peak"] for q in rows)} (submission-sampled)')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('snapshot', type=Path)
    summarize(parser.parse_args().snapshot)
