#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Reject incomplete or unqualified performance evidence, without launching VMs."""
import sys
from pathlib import Path
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from network_benchmark import parse, records


def fixture():
    lines = ['network-bench-config owners=2 clients=2 iterations=128 warmup=16 samples=5']
    lines.append('network-bench-tuning spins=128 nic_batch=0 checksum_avx2=0')
    for role in ('app', 'stack', 'nic', 'nic'):
        lines.append(f'network-bench-wait role={role} mode=3 cpus=2 features=1 usable=1 tsc_hz=4000000000')
    for role in ('stack', 'nic', 'nic'):
        for owner in range(2):
            lines.append(f'network-bench-waits role={role} owner={owner} hardware=1 pauses=0 waits=0')
    for sample in range(5):
        for workload in range(4):
            for mode in range(1 if workload == 3 else 2):
                for geometry in range(1 if workload == 3 else 2):
                    key = f'sample={sample} workload={workload} mode={mode} bytes={1024 if geometry else 64} depth={8 if geometry else 1}'
                    lines.append(f'network-bench {key} operations=256 ns=2000000 p50_ns=300 p99_ns=1000 hardware={mode} pauses=0 direct={mode * 512} client_cpus=3')
                    for role in ('app', 'stack', 'nic0', 'nic1'):
                        lines.append(f'network-bench-cpu role={role} {key} user_ns=10 kernel_ns=5 irq_ns=2 rss_before=4096 rss_after=4096')
    for kind in ('udp', 'tcp', 'output', 'fragment_output', 'stream_output', 'errors', 'frames'):
        lines.append(f'network-bench-queues kind={kind} publications=100 pressure=0 peak=8 capacity=32')
    for owner in range(2):
        lines.append(f'network-bench-timers owner={owner} late=0 sum_ns=0 max_ns=0')
        lines.append(f'network-srv: worker={owner} cpu={owner} socket-owners=2 NICs=2 placement verified')
        lines.append(f'network-srv: frames owner={owner} handoffs=10 drops=0')
        for identity in (3, 4):
            lines.append(f'nic: instance={identity} queue={owner} cpu={owner} placement verified')
            lines.append(f'nic: queue={owner} shared-TX=100 shared-RX=100 drops=0 peak-TX=4 waits=20 instance={identity}')
    return '\n'.join(lines + ['network-bench: passed'])


class Evidence(unittest.TestCase):
    def test_complete(self):
        self.assertEqual(len(parse(fixture(), 2, 'mwaitx')['samples']), 65)

    def test_growing_owner_lanes(self):
        source = fixture().replace('peak=8 capacity=32', 'peak=45 inline_records=32')
        self.assertEqual(len(parse(source, 2, 'mwaitx')['samples']), 65)
        for altered in (source.replace('peak=45', 'peak=101', 1),
                        source.replace('inline_records=32', 'inline_records=31', 1),
                        source.replace('inline_records=32', 'inline_records=32 capacity=32', 1)):
            with self.assertRaises(ValueError):
                parse(altered, 2, 'mwaitx')

    def test_partial_serial(self):
        self.assertEqual(records('sample x=1\nsample x', 'sample '), [{'x': '1'}])

    def test_reject(self):
        source = fixture()
        mutations = [
            source.replace('network-bench: passed', ''), source + '\n[panic]',
            source.replace('spins=128', 'spins=0'),
            source.replace('nic_batch=0', 'nic_batch=2'),
            source.replace('usable=1', 'usable=0', 1),
            source.replace('hardware=1 pauses=0 waits=0', 'hardware=0 pauses=0 waits=0', 1),
            source.replace('pauses=0', 'pauses=1', 1),
            source.replace('mode=1 bytes=64 depth=1 operations=256', 'mode=1 bytes=64 depth=1 operations=255', 1),
            source.replace('direct=512', 'direct=0', 1),
            source.replace('client_cpus=3', 'client_cpus=1', 1),
            source.replace('peak=8 capacity=32', 'peak=33 capacity=32', 1),
            source.replace('kind=stream_output', 'kind=output', 1),
            source.replace('role=nic1 sample=0', 'role=nic0 sample=0', 1),
            source.replace('shared-RX=100', 'shared-RX=0', 1),
            source.replace('drops=0', 'drops=1', 1),
            source.replace('worker=1 cpu=1', 'worker=1 cpu=0', 1),
            source.replace('owner=1 late=0', 'owner=0 late=0', 1),
            source.replace('frames owner=1', 'frames owner=0', 1),
        ]
        for altered in mutations:
            with self.subTest(altered=altered[-100:]):
                with self.assertRaises(ValueError): parse(altered, 2, 'mwaitx')


if __name__ == '__main__':
    unittest.main()
