# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Reject incomplete or contradictory guest worker-placement evidence."""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from nic_test import verify_placement, verify_idle, verify_nic_groups


def transcript(owners, cpus):
    return ''.join(f'network-srv: worker={i} cpu={i % cpus} socket-owners={owners} '
                   f'NICs={nics} scheduler-managed\n'
                   for nics in (2, 1) for i in range(max(owners, nics)))


class Placement(unittest.TestCase):
    def test_valid_counts(self):
        for owners in (1, 2, 4, 8, 16, 32):
            for cpus in (2, 4, 8, 16):
                result = verify_placement(transcript(owners, cpus), owners, cpus)
                self.assertEqual(result['socket_owners'], owners)

    def test_scheduler_managed_workers(self):
        # A migration-capable worker can start on any online CPU; repeated CPUs
        # are valid and do not change the worker/queue ownership checks.
        text = transcript(4, 2)
        self.assertEqual(verify_placement(text, 4, 2)['socket_owners'], 4)
        with self.assertRaises(RuntimeError):
            verify_placement(text.split('\n', 1)[1], 4, 2)

    def test_scheduler_managed_nic_queues(self):
        text = ('nic: backend=virtio-net DMA-bytes=2129920 queue-pairs=2 instance=9 '
                'RX-depth=256 TX-depth=256\n'
                'nic: instance=9 queue=0 cpu=1 scheduler-managed\n'
                'nic: instance=9 queue=1 cpu=1 scheduler-managed\n')
        self.assertEqual(len(verify_nic_groups(text, 2, 2)[9]['workers']), 2)
        for bad in (text.rsplit('nic:', 1)[0], text + text.splitlines()[1],
                    text.replace('cpu=1', 'cpu=2')):
            with self.assertRaises(RuntimeError):
                verify_nic_groups(bad, 2, 2)

    def test_idle_evidence(self):
        for owners in (1, 2, 4, 8, 16, 32):
            text = ''.join(f'network-srv: idle owner={i} waits=12 timed=4\n'
                           for nics in (2, 1) for i in range(max(owners, nics)))
            self.assertEqual(len(verify_idle(text, owners)), max(owners, 2) + owners)
            for bad in ('', text.split('\n', 1)[1], text + text.splitlines()[0],
                        text.replace('waits=12', 'waits=0'), text.replace('timed=4', 'timed=13')):
                with self.assertRaises(RuntimeError):
                    verify_idle(bad, owners)

    def test_missing_duplicate_and_invalid(self):
        good = transcript(4, 4)
        bad = ['', good.split('\n', 1)[1], good + good.splitlines()[0],
               good.replace('cpu=3', 'cpu=4'), good.replace('socket-owners=4', 'socket-owners=8'),
               good.replace('worker=3', 'worker=4'), good.replace('NICs=2', 'NICs=3'),
               good.replace('scheduler-managed', 'placement verified')]
        for text in bad:
            with self.assertRaises(RuntimeError):
                verify_placement(text, 4, 4)


if __name__ == '__main__':
    unittest.main()
