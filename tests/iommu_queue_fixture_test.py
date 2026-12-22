# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Reject partial or inconsistent evidence in the live queue-pressure runner."""
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from iommu_queue_fixture import QueueFixture


class Fixture(QueueFixture):
    def __init__(self, output):
        self.stalled = False
        self.acks = []
        self.observations = []
        super().__init__(None, None, output, self.qmp_commands)

    def qmp_commands(self, _, commands):
        self.stalled = commands[0][1]['value']
        return [None, self.stalled]

    def registers(self, _, peer=False):
        return self.observations.pop(0)

    def acknowledge(self, key):
        self.acks.append(key)


class QueueEvidenceTest(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory()
        self.addCleanup(self.temp.cleanup)
        self.fixture = Fixture(Path(self.temp.name) / 'queue.json')

    def stall(self, number=1):
        self.fixture.observations = [{'head': 1216, 'tail': 1216, 'used': 0}]
        self.fixture.poll(f'device-queue: QEMU stall ready round={number}')

    def full(self, number=1):
        self.fixture.observations = [{'head': 1216, 'tail': 928, 'used': 238}]
        self.fixture.poll(f'device-queue: QEMU full ready round={number}')

    def test_complete_rounds_and_guest_markers(self):
        for number in range(1, 4):
            self.stall(number)
            self.assertTrue(self.fixture.stalled)
            self.full(number)
            self.fixture.observations = [{'head': 1216, 'tail': 1008, 'used': 243}]
            self.fixture.poll(f'device-queue: containment submitted round={number}')
            self.assertFalse(self.fixture.stalled)
        self.assertEqual(self.fixture.acks, ['s', 'f'] * 3)
        with self.assertRaises(RuntimeError):
            self.fixture.verify('device-queue: live queue wraparound and recovery passed')
        markers = '\n'.join(f'device-queue: backpressure containment retry DMA/IRQ passed round={i}'
                            for i in range(1, 4))
        self.fixture.verify(markers + '\ndevice-queue: live queue wraparound and recovery passed')

    def test_incomplete_injection(self):
        self.stall()
        with self.assertRaises(RuntimeError):
            self.fixture.verify('device-queue: live queue wraparound and recovery passed')

    def test_unstalled_head(self):
        self.stall()
        self.fixture.observations = [{'head': 1232, 'tail': 944, 'used': 238}]
        with self.assertRaises(RuntimeError):
            self.fixture.poll('device-queue: QEMU full ready round=1')
        self.assertEqual(self.fixture.acks, ['s'])

    def test_missing_containment_descriptors(self):
        self.stall()
        self.full()
        self.fixture.observations = [{'head': 1216, 'tail': 928, 'used': 238}]
        with self.assertRaises(RuntimeError):
            self.fixture.poll('device-queue: containment submitted round=1')
        self.assertTrue(self.fixture.stalled)

    def test_split_engine_retirement(self):
        self.fixture.multi_unit = True
        for number in range(1, 4):
            self.fixture.observations = [
                {'head': 1216, 'tail': 1216, 'used': 0},
                {'head': 96, 'tail': 96, 'used': 0}]
            self.fixture.poll(f'device-queue: QEMU stall ready round={number}')
            self.full(number)
            self.fixture.observations = [
                {'head': 1216, 'tail': 928, 'used': 238},
                {'head': 176, 'tail': 176, 'used': 0}]
            self.fixture.poll(f'device-queue: QEMU independent ready round={number}')
            self.assertFalse(self.fixture.stalled)
        self.assertEqual(self.fixture.acks, ['u', 'f', 'i'] * 3)
        markers = '\n'.join(f'device-queue: backpressure containment retry DMA/IRQ passed round={i}'
                            for i in range(1, 4))
        self.fixture.verify(markers + '\ndevice-queue: live queue wraparound and recovery passed')
        del self.fixture.rounds[-1]['peer_retired']
        with self.assertRaises(RuntimeError):
            self.fixture.verify(markers + '\ndevice-queue: live queue wraparound and recovery passed')

    def test_split_peer_must_complete(self):
        self.fixture.multi_unit = True
        self.fixture.observations = [
            {'head': 1216, 'tail': 1216, 'used': 0},
            {'head': 96, 'tail': 96, 'used': 0}]
        self.fixture.poll('device-queue: QEMU stall ready round=1')
        self.full()
        self.fixture.observations = [
            {'head': 1216, 'tail': 928, 'used': 238},
            {'head': 96, 'tail': 96, 'used': 0}]
        with self.assertRaises(RuntimeError):
            self.fixture.poll('device-queue: QEMU independent ready round=1')
        self.assertTrue(self.fixture.stalled)

    def test_injection_readback(self):
        self.fixture.commands = lambda *_: [None, False]
        with self.assertRaises(RuntimeError):
            self.stall()
        self.assertEqual(self.fixture.acks, [])


if __name__ == '__main__':
    unittest.main()
