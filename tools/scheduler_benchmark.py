#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Validate and retain controlled scheduler workloads from a pinned KVM boot."""
from qemu_platform import GUEST_MEMORY_MIB
import argparse
import hashlib
import json
from pathlib import Path
import platform
import re
import statistics
import subprocess
import sys

ROOT = Path(__file__).resolve().parent.parent
SGR = re.compile(r'\x1b\[[0-9;]*m')
LOADS = {'pinned', 'balanced', 'floating', 'sleeper', 'imbalanced'}
EXTENDED = {'weighted', 'sustained', 'group-shared', 'streaming', 'affinity-churn'}


def parse(output, cpus, policy="fifo", protect_ns=0):
    records = {}
    for line in SGR.sub('', output).splitlines():
        if not line.startswith(('smt-placement ', 'smt-pair ', 'smt-spread ', 'sched-bench-config ', 'sched-topology ', 'sched-case ',
                                'sched-task ', 'sched-hist ', 'sched-cpu ', 'sched-latency ')):
            continue
        kind, *fields = line.split()
        row = {}
        for field in fields:
            key, value = field.split('=', 1)
            if key in row:
                raise ValueError('duplicate field')
            row[key] = value if key in ('name', 'policy') else int(value, 0)
            if isinstance(row[key], int) and row[key] < 0:
                raise ValueError('negative benchmark counter')
        records.setdefault(kind, []).append(row)
    configs = records.get('sched-bench-config', [])
    if len(configs) != 1 or configs[0]['cpus'] != cpus:
        raise ValueError('missing/duplicate/mismatched scheduler configuration')
    config = configs[0]
    if config['policy'] != policy or config['samples'] != 3 or config['warmup'] != 1:
        raise ValueError('unexpected policy or sample configuration')
    if config.get('protect_ns', 0) != protect_ns:
        raise ValueError('unexpected dispatch protection')
    loads = LOADS | ((EXTENDED - ({'weighted'} if policy == 'fifo' else set()))
                     if config.get('extended', 0) else set())
    topology = records.get('sched-topology', [])
    if sorted(r['cpu'] for r in topology) != list(range(cpus)):
        raise ValueError('incomplete guest topology')
    topology.sort(key=lambda r: r['cpu'])
    for row in topology:
        for field in ('siblings', 'llc'):
            mask = row[field]
            if not mask & (1 << row['cpu']) or mask >> cpus:
                raise ValueError('invalid guest topology mask')
            if any(mask & (1 << p['cpu']) and p[field] != mask for p in topology):
                raise ValueError('asymmetric guest topology')
    first = topology[0]
    siblings = [p['cpu'] for p in topology if p['cpu'] and p['known'] and first['known'] and
               first['siblings'] & (1 << p['cpu'])]
    same = [p['cpu'] for p in topology if p['known'] and first['known'] and
            first['llc'] & (1 << p['cpu']) and not first['siblings'] & (1 << p['cpu'])]
    other = [p['cpu'] for p in topology if p['known'] and first['known'] and
             not first['llc'] & (1 << p['cpu'])]
    for kind in ('smt-pair', 'smt-placement'):
        pairs = records.get(kind, [])
        if not pairs:
            continue
        if (len(pairs) != 16 or cpus != 8 or not config.get('extended')
                or any(row['llc'] != 255 or row['siblings'] != 3 << (row['cpu'] & ~1)
                       for row in topology)):
            raise ValueError('incomplete SMT pairing trials or incompatible topology')
        for i, row in enumerate(pairs):
            if (row['trial'] != i or row['paired'] != int(i % 4 in (0, 3))
                    or row['shared'] != int(i // 4 % 2 == 0) or not row['ops']
                    or row['max_ns'] < row['p99_ns']
                    or (kind == 'smt-placement' and row['matches'] > 4)):
                raise ValueError('invalid SMT pairing trial')
    spread = records.get('smt-spread', [])
    if config.get('smt_spread') and siblings and same and topology[same[-1]]['siblings'].bit_count() > 1:
        if len(spread) != 16:
            raise ValueError('incomplete SMT spread trials')
        for i, row in enumerate(spread):
            if (row['sample'] != i or row['mode'] != (2 if i % 4 in (1, 2) else 1)
                    or row['periodic'] != int(i >= 8) or not row['ops']):
                raise ValueError('invalid SMT spread trial')
    names = loads | {'same-cpu'} | ({'same-llc'} if same else set()) | ({'cross-llc'} if other else set())
    # Older benchmark images omit the dedicated sibling handoff.
    if siblings and (config.get('smt_handoff', 0) or
                     any(r['name'] == 'same-core' for r in records.get('sched-case', []))):
        names.add('same-core')
    if config.get('extended', 0):
        names.add('fan-in')
    cases = records.get('sched-case', [])
    expected = {(name, sample) for name in names for sample in range(4)}
    identities = [(r['name'], r['sample']) for r in cases]
    if len(identities) != len(expected) or set(identities) != expected:
        raise ValueError('incomplete/duplicate workload samples')
    for kind in ('sched-task', 'sched-hist', 'sched-cpu', 'sched-latency'):
        if any((r['name'], r['sample']) not in expected for r in records.get(kind, [])):
            raise ValueError('record for unknown workload')
    summary = []
    for case in cases:
        name, sample = case['name'], case['sample']
        count = (4 if name in ('pinned', 'sleeper', 'weighted') else cpus * 2) if name in loads else 2
        if name == 'fan-in':
            count = cpus + 1
        if case['tasks'] != count:
            raise ValueError('wrong task count')

        def rows(kind):
            return [r for r in records.get(kind, []) if (r['name'], r['sample']) == (name, sample)]

        tasks = rows('sched-task')
        if sorted(t['task'] for t in tasks) != list(range(count)):
            raise ValueError('missing/duplicate task results')
        histograms = rows('sched-hist')
        if any(h['task'] >= count or h['task'] < 0 or not 0 <= h['bucket'] < 32 or h['count'] <= 0
               for h in histograms):
            raise ValueError('invalid runnable-wait histogram')
        if len({(h['task'], h['bucket']) for h in histograms}) != len(histograms):
            raise ValueError('duplicate histogram bucket')
        for task in tasks:
            if not task['ops'] or not task['scheduled_ns'] or task['cross_llc'] > task['migrations']:
                raise ValueError('invalid execution statistics')
            if sum(h['count'] for h in histograms if h['task'] == task['task']) != task['dispatches']:
                raise ValueError('histogram/dispatch accounting mismatch')
        cpu_rows = rows('sched-cpu')
        latencies = rows('sched-latency')
        if sorted(r['cpu'] for r in cpu_rows) != list(range(cpus)):
            raise ValueError('invalid CPU counter coverage')
        for row in cpu_rows:
            if policy == 'eevdf-shared' and any(field not in row for field in
                    ('shared_rebuilds', 'shared_flows', 'shared_lifetime_hold_max_ns')):
                raise ValueError('incomplete shared-domain counters')
            if policy in ('eevdf-llc', 'eevdf-shared') or 'assist_attempts' in row:
                fields = ('assist_attempts', 'assist_peers', 'assist_threads',
                          'assist_pushes', 'assist_cross_llc', 'balance_expiries')
                if any(field not in row for field in fields):
                    raise ValueError('incomplete assistance counters')
                if (row['assist_pushes'] > row['assist_attempts'] or
                        row['assist_cross_llc'] > row['assist_pushes'] or
                        row['assist_threads'] > 4 * row['assist_attempts'] +
                        (4 if policy == 'eevdf-shared' else 2) * row['probes']):
                    raise ValueError('assistance counters exceed work bounds')
        if name in loads:
            if latencies:
                raise ValueError('invalid CPU counter coverage')
            if any(r['contended'] > r['locks'] or r['steals'] > r['probes'] for r in cpu_rows):
                raise ValueError('invalid CPU counters')
        elif name == 'fan-in':
            if len(latencies) != cpus * 127 or any(r['task'] >= cpus for r in latencies):
                raise ValueError('invalid fan-in latency samples')
            if any(sum(r['task'] == task for r in latencies) != 127 for task in range(cpus)):
                raise ValueError('missing fan-in producer samples')
            if any(t['ops'] != (cpus * 128 if t['task'] == cpus else 128) for t in tasks):
                raise ValueError('fan-in producer did not complete')
        else:
            target = case['target']
            if (name == 'same-cpu' and target != 0 or name == 'same-llc' and target not in same or
                    name == 'same-core' and target not in siblings or name == 'cross-llc' and target not in other):
                raise ValueError('handoff target contradicts guest topology')
            if len(latencies) != 254 or any(r['task'] not in (0, 1) or r['ns'] < 0 for r in latencies):
                raise ValueError('invalid handoff samples')
            if any(sum(r['task'] == task for r in latencies) != 127 for task in (0, 1)):
                raise ValueError('missing handoff direction')
        if sample == 0:
            continue
        item = dict(name=name, sample=sample, total_ops=sum(t['ops'] for t in tasks),
                    scheduled_ns=[t['scheduled_ns'] for t in tasks],
                    ready_max_ns=max(t['ready_max_ns'] for t in tasks),
                    migrations=sum(t['migrations'] for t in tasks),
                    cross_llc=sum(t['cross_llc'] for t in tasks))
        if latencies:
            values = sorted(r['ns'] for r in latencies)
            item.update(handoff_p50_ns=statistics.median(values), handoff_p99_ns=values[(99 * len(values) + 99) // 100 - 1],
                        handoff_max_ns=max(values))
        summary.append(item)
    return dict(config=config, records=records, summary=summary)


def check_placement(data, affinity):
    if not affinity['verified']:
        raise ValueError('affinity verification did not finish')
    host = {row['cpu']: row for row in affinity['host']}
    pins = affinity['vcpu_cpus']
    topology = data['records']['sched-topology']
    for row in topology:
        if not row['known']:
            raise ValueError('guest cache topology unavailable')
        for peer in topology:
            for guest_field, host_field in (('llc', 'llc_cpus'), ('siblings', 'siblings')):
                actual = bool(row[guest_field] & (1 << peer['cpu']))
                expected = pins[peer['cpu']] in host[pins[row['cpu']]][host_field]
                if actual != expected:
                    raise ValueError('guest topology disagrees with physical host placement')


def main():
    parser = argparse.ArgumentParser(__doc__)
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--cpus', type=int, required=True)
    parser.add_argument('--policy', choices=('fifo', 'eevdf-local', 'eevdf-llc', 'eevdf-shared'), default='eevdf-llc')
    parser.add_argument('--protect-ns', type=int, help='default: 50000 for EEVDF, 0 for FIFO')
    parser.add_argument('--topology', required=True)
    parser.add_argument('--vcpu-cpus', required=True)
    parser.add_argument('--helper-cpus', required=True)
    parser.add_argument('--memory', default=str(GUEST_MEMORY_MIB))
    args = parser.parse_args()
    if args.protect_ns is None:
        args.protect_ns = 50000 if args.policy != 'fifo' else 0
    if args.output.exists():
        parser.error('output exists; preserve previous measurements')
    args.output.mkdir(parents=True)
    cpuinfo = Path('/proc/cpuinfo').read_text()
    # QEMU deliberately excludes topoext from host auto-enablement. This is
    # emulated enumeration, not passthrough of an unsupported instruction set.
    cpu = 'host,migratable=off,enforce=on'
    if 'AuthenticAMD' in cpuinfo:
        cpu += ',topoext=on'
    command = [sys.executable, str(ROOT/'tools/smoke.py'), '--disk', str(args.disk),
               '--accel', 'kvm', '--cpu', cpu, '--native-wait', '--cpus', str(args.cpus),
               '--topology', args.topology, '--vcpu-cpus', args.vcpu_cpus,
               '--helper-cpus', args.helper_cpus, '--affinity-report', str(args.output/'affinity.json'),
               '--pin-checkpoint', 'sched-bench: placement checkpoint',
               '--pin-measurement-start', 'sched-bench-config', '--expect', 'sched-bench: passed',
               '--timeout', '180', '--memory', args.memory]
    image_hash = hashlib.sha256(args.disk.read_bytes()).hexdigest()
    result = subprocess.run(command, capture_output=True, text=True)
    output = result.stdout + result.stderr
    (args.output/'serial.log').write_text(output)
    if result.returncode:
        raise SystemExit(f'VM failed: {args.output}/serial.log')
    if hashlib.sha256(args.disk.read_bytes()).hexdigest() != image_hash:
        raise ValueError('benchmark image changed during run')
    data = parse(output, args.cpus, args.policy, args.protect_ns)
    affinity = json.loads((args.output/'affinity.json').read_text())
    check_placement(data, affinity)
    source_paths = subprocess.check_output(
        ['git', 'ls-files', '-z', '--cached', '--others', '--exclude-standard'], cwd=ROOT
    ).decode().split('\0')
    source_hashes = {name: hashlib.sha256((ROOT/name).read_bytes()).hexdigest()
                     for name in source_paths if name and (ROOT/name).is_file()}
    qemu = ROOT/'build/tools/qemu-build/qemu-system-x86_64'
    from build_profile import capture
    data['metadata'] = dict(command=command, build_profile=capture(args.disk), image_sha256=image_hash, affinity=affinity,
                            source_sha256=source_hashes, host=platform.uname()._asdict(),
                            host_cpu=cpuinfo.split('\n\n', 1)[0],
                            revision=subprocess.check_output(['git', 'rev-parse', 'HEAD'], cwd=ROOT, text=True).strip(),
                            diff=subprocess.check_output(['git', 'diff'], cwd=ROOT, text=True),
                            qemu_sha256=hashlib.sha256(qemu.read_bytes()).hexdigest(),
                            qemu_revision=subprocess.check_output(['git', '-C', str(ROOT/'qemu'), 'rev-parse', 'HEAD'], text=True).strip(),
                            note='Instrumented scheduled wall time, not host CPU residency. '
                                 'Per-thread counters cover worker lifetime; CPU deltas cover gate release/join. '
                                 'Lock timing includes clock instrumentation overhead.')
    (args.output/'results.json').write_text(json.dumps(data, indent=2)+'\n')
    print(f'PASS: topology/affinity and {len(data["summary"])} measured workload samples: {args.output}')


if __name__ == '__main__':
    main()
