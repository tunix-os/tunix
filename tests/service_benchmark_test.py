#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Reject incomplete or unqualified service benchmark evidence."""
import importlib.util
from pathlib import Path
import unittest

spec = importlib.util.spec_from_file_location(
    'service_benchmark', Path(__file__).resolve().parents[1] / 'tools/service_benchmark.py')
benchmark = importlib.util.module_from_spec(spec)
spec.loader.exec_module(benchmark)


def fixture():
    lines = ['service-bench-config cpus=2 tsc_hz=1000 features=2 usable=2 hardware=waitpkg '
             'samples=5 warmup=32 iterations=128 workers=2 batch=4 header_bytes=80']
    workloads = [('isolated', transport, size, depth)
                 for transport in ('copied', 'shared') for size in (64, 1024, 65536)
                 if transport == 'shared' or size <= 1024 for depth in (1, 8)]
    workloads += [('mixed', transport, 1024, 1) for transport in ('copied', 'shared')]
    for mode in ('auto', 'waitpkg'):
        for case, transport, size, depth in workloads:
            for sample in range(5):
                row = dict(mode=mode, case=case, transport=transport, bytes=size, depth=depth,
                           sample=sample, requests=128, ns=1000, peak_requests=depth,
                           p50_ns=1, p95_ns=2, p99_ns=3, max_ns=4,
                           busy_measured_requests=8 if case == 'mixed' else 0,
                           compute_batches=1 if case == 'mixed' else 0,
                           client_tx_bytes=128*(160 + (size if transport == 'copied' else 0)),
                           client_rx_bytes=128*(160 + (size if transport == 'copied' else 0)))
                for who in ('client', 'worker', 'dispatcher', 'busy'):
                    row[who + '_hardware'] = 1
                    row[who + '_pauses'] = 0
                lines.append('service-bench ' + ' '.join(f'{key}={value}' for key, value in row.items()))
    return '\n'.join(lines)


class EvidenceTests(unittest.TestCase):
    def test_complete(self):
        _, rows = benchmark.parse(fixture(), 'waitpkg')
        self.assertEqual(len(rows), 24)

    def test_reject_invalid_evidence(self):
        original = fixture()
        corruptions = [
            original.rsplit('\n', 1)[0],  # Missing sample.
            original + '\n' + original.splitlines()[-1],
            original.replace('cpus=2', 'cpus=1'),
            original.replace('tsc_hz=1000', 'tsc_hz=0'),
            original.replace('usable=2', 'usable=0'),
            original.replace('features=2', 'features=0'),
            original.replace('worker_hardware=1', 'worker_hardware=0'),
            original.replace('mode=auto', 'mode=park'),
            original.replace('worker_pauses=0', 'worker_pauses=1'),
            original.replace('compute_batches=1', 'compute_batches=0'),
            original.replace('busy_measured_requests=8', 'busy_measured_requests=0'),
            original.replace('p99_ns=3', 'p99_ns=5'),
            original.replace('client_tx_bytes=28672', 'client_tx_bytes=1'),
            original + '\nservice-bench: FAILED errno=12',
        ]
        for number, corrupted in enumerate(corruptions):
            with self.subTest(number=number), self.assertRaises(ValueError):
                benchmark.parse(corrupted, 'waitpkg')


class DependencyEvidence(unittest.TestCase):
    def test_gates(self):
        good = ('dependency-bench-config cpus=2 tsc_hz=1000 features=1 usable=1 warmup=0 measured=16\n'
                'dependency-worker claims=32 queue_ns=100 last_wake_overlap_ns=20 busy_at_accept=4\n'
                'dependency-bench-execution front_hardware=3 leaf_hardware=4 pauses=0\n'
                'service-demo: dependency queue samples=32 queue_ns=100 queue_max_ns=50 publish_ns=40 publish_max_ns=20\n'
                'service-demo: dependency timing samples=32 wait_ns=100 wait_max_ns=50 retire_ns=40 retire_max_ns=20\n'
                'service-demo: passed\n')
        good += ''.join(f'dependency-wake participant={i} samples=1 ns=100 max_ns=100 runnable_samples=2\n' for i in range(4))
        benchmark.parse_dependency(good, 'mwaitx')
        for old, new in [('usable=1', 'usable=0'), ('usable=1', 'usable=3'), ('pauses=0', 'pauses=1'),
                         ('front_hardware=3', 'front_hardware=0'),
                         ('last_wake_overlap_ns=20', 'last_wake_overlap_ns=101'),
                         ('busy_at_accept=4', 'busy_at_accept=33'),
                         ('leaf_hardware=4', 'leaf_hardware=0'), ('samples=32', 'samples=31'),
                         ('wait_max_ns=50', 'wait_max_ns=101'), ('queue_ns=100', 'queue_ns=-1'),
                         ('participant=3', 'participant=2'), ('runnable_samples=2', 'runnable_samples=0'),
                         ('max_ns=100', 'max_ns=101'), ('warmup=0', 'warmup=1'),
                         ('service-demo: passed', 'service-demo: FAILED')]:
            with self.assertRaises(ValueError):
                benchmark.parse_dependency(good.replace(old, new), 'mwaitx')
        with self.assertRaises(ValueError):
            benchmark.parse_dependency(good + good, 'mwaitx')


if __name__ == '__main__':
    unittest.main()
