# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Reject incomplete measurements and incorrect physical/guest cache placement."""
from pathlib import Path
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent.parent/'tools'))
from scheduler_benchmark import parse, check_placement


def fixture(extended=False, policy='fifo'):
    lines = [f'sched-bench-config policy={policy} cpus=1 samples=3 warmup=1 extended={int(extended)}',
             'sched-topology cpu=0 siblings=1 llc=1 known=1']
    names = ['pinned', 'balanced', 'floating', 'sleeper', 'imbalanced', 'same-cpu']
    if extended:
        names += ['sustained', 'group-shared', 'streaming', 'affinity-churn', 'fan-in']
        if policy != 'fifo':
            names += ['weighted']
    for sample in range(4):
        for name in names:
            count = 4 if name in ('pinned', 'sleeper', 'weighted') else 2
            lines.append(f'sched-case name={name} sample={sample} tasks={count} target=0')
            for task in range(count):
                prefix = f'name={name} sample={sample} task={task}'
                lines.append(f'sched-task {prefix} ops=128 scheduled_ns=1000 dispatches=2 '
                             'migrations=0 cross_llc=0 ready_max_ns=10')
                lines.append(f'sched-hist {prefix} bucket=2 count=2')
                if name == 'same-cpu' or (name == 'fan-in' and task == 0):
                    lines.extend(f'sched-latency {prefix} ns=100' for _ in range(127))
            lines.append(f'sched-cpu name={name} sample={sample} cpu=0 '
                         'locks=10 contended=1 steals=0 probes=0 '
                         'assist_attempts=0 assist_peers=0 assist_threads=0 '
                         'assist_pushes=0 assist_cross_llc=0 balance_expiries=0 '
                         'shared_rebuilds=0 shared_flows=0 shared_lifetime_hold_max_ns=0')
    return '\n'.join(lines)


class ParserTests(unittest.TestCase):
    def test_extended(self):
        output = fixture(True, 'eevdf-llc')
        data = parse(output, 1, 'eevdf-llc')
        self.assertEqual(len(data['summary']), 36)
        with self.assertRaises(ValueError):
            parse(output.replace('sched-latency name=fan-in', 'ignored name=fan-in', 1), 1, 'eevdf-llc')
        with self.assertRaises(ValueError):
            parse(output.replace('sched-case name=weighted', 'ignored name=weighted', 1), 1, 'eevdf-llc')

    def test_complete_and_warmup_excluded(self):
        data = parse(fixture(), 1)
        self.assertEqual(len(data['summary']), 18)
        self.assertEqual({r['sample'] for r in data['summary']}, {1, 2, 3})

    def test_missing_duplicate_or_inconsistent(self):
        original = fixture()
        variants = [original.replace('sched-case name=pinned sample=0', 'ignored name=pinned sample=0'),
                    original+'\nsched-topology cpu=0 siblings=1 llc=1 known=1',
                    original.replace('bucket=2 count=2', 'bucket=2 count=1', 1),
                    original.replace('contended=1', 'contended=11', 1),
                    original.replace('assist_pushes=0', 'assist_pushes=1', 1),
                    original.replace('assist_threads=0', 'assist_threads=1', 1),
                    original.replace('ns=100\n', 'ns=-100\n', 1),
                    original.replace('policy=fifo', 'policy=eevdf')]
        for value in variants:
            with self.subTest(value=value[:60]), self.assertRaises(ValueError):
                parse(value, 1)

    def test_expected_policy(self):
        for policy in ('eevdf-local', 'eevdf-llc', 'eevdf-shared'):
            output = fixture().replace('policy=fifo', 'policy=' + policy)
            self.assertEqual(parse(output, 1, policy)['config']['policy'], policy)
            with self.assertRaises(ValueError):
                parse(output, 1)
            with self.assertRaises(ValueError):
                parse(fixture(), 1, policy)

    def test_protection_configuration(self):
        output = fixture().replace('warmup=1', 'warmup=1 protect_ns=50000')
        self.assertEqual(parse(output, 1, protect_ns=50000)['config']['protect_ns'], 50000)
        with self.assertRaises(ValueError):
            parse(output, 1)

    def test_shared_counters_required(self):
        output = fixture().replace('policy=fifo', 'policy=eevdf-shared')
        for field in ('shared_rebuilds', 'shared_flows', 'shared_lifetime_hold_max_ns'):
            with self.subTest(field=field), self.assertRaises(ValueError):
                parse(output.replace(f' {field}=0', '', 1), 1, 'eevdf-shared')

    def test_host_mapping(self):
        rows = [dict(cpu=0, siblings=1, llc=3, known=1),
                dict(cpu=1, siblings=2, llc=3, known=1)]
        data = {'records': {'sched-topology': rows}}
        affinity = dict(verified=True, vcpu_cpus=[1, 2], host=[
            dict(cpu=1, siblings=[1, 17], llc_cpus=[1, 2, 17, 18]),
            dict(cpu=2, siblings=[2, 18], llc_cpus=[1, 2, 17, 18])])
        check_placement(data, affinity)
        rows[1]['llc'] = 2
        with self.assertRaises(ValueError):
            check_placement(data, affinity)
        rows[1]['llc'] = 3
        rows[1]['known'] = 0
        with self.assertRaises(ValueError):
            check_placement(data, affinity)


if __name__ == '__main__':
    unittest.main()
