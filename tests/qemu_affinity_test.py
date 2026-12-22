# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Host-side checks for topology plans and affinity rejection."""
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'tools'))
import qemu_affinity as affinity


def topology():
    return [dict(cpu=i, package=0, core=i % 16, siblings=[i % 16, i % 16 + 16],
                 llc_cpus=list(range((i % 16 // 8) * 8, (i % 16 // 8) * 8 + 8)) +
                          list(range((i % 16 // 8) * 8 + 16, (i % 16 // 8) * 8 + 24)))
            for i in range(32)]


class AffinityTests(unittest.TestCase):
    def test_lists(self):
        self.assertEqual(affinity.cpu_list('9,1-3,17'), [9, 1, 2, 3, 17])
        for value in ('', '-1', '1,1', '1-3,2', '3-1', '1-2-3', 'a', '1,'):
            with self.subTest(value=value), self.assertRaises(ValueError):
                affinity.cpu_list(value)

    def test_same_and_split(self):
        same, split = (affinity.plan(topology(), 4, n) for n in (1, 2))
        self.assertEqual(same['vcpu_cpus'], [1, 2, 3, 4])
        self.assertEqual(split['vcpu_cpus'], [1, 2, 9, 10])
        self.assertEqual(same['helper_cpus'], [0, 8, 16, 24])
        self.assertEqual(same['helper_cpus'], split['helper_cpus'])
        for profile in (same, split):
            affinity.validate_pins(profile['vcpu_cpus'], profile['helper_cpus'], topology())

    def test_capacity_and_cpuset(self):
        for count, domains in ((0, 1), (3, 2), (16, 2), (4, 3), (4, 0)):
            with self.subTest(count=count, domains=domains), self.assertRaises(ValueError):
                affinity.plan(topology(), count, domains)
        # Sparse permitted CPUs must not admit offline/disallowed siblings.
        rows = [r for r in topology() if r['cpu'] in (1, 3, 5, 7, 9, 11, 13, 15)]
        result = affinity.plan(rows, 4, 2)
        self.assertEqual(result['vcpu_cpus'], [3, 5, 11, 13])
        self.assertEqual(result['helper_cpus'], [1, 9])

    def test_smt(self):
        result = affinity.plan(topology(), 8, 2, True)
        self.assertEqual(result['vcpu_cpus'], [1, 17, 2, 18, 9, 25, 10, 26])
        self.assertEqual(result['topology'], '8,sockets=1,dies=2,cores=2,threads=2')
        affinity.validate_pins(result['vcpu_cpus'], result['helper_cpus'], topology())
        with self.assertRaises(ValueError):
            affinity.plan([r for r in topology() if r['cpu'] < 16], 8, 2, True)

    def test_invalid_affinity(self):
        for pins, helpers in (([1, 1], [0]), ([1], [17]), ([1], [32]), ([], [0]),
                              ([1], []), ([1], [0, 0])):
            with self.subTest(pins=pins, helpers=helpers), self.assertRaises(ValueError):
                affinity.validate_pins(pins, helpers, topology())

    def test_sysfs_and_asymmetric_rejection(self):
        with tempfile.TemporaryDirectory() as temp:
            root = Path(temp)
            (root/'online').write_text('1,3')
            for cpu in (1, 3):
                directory = root/f'cpu{cpu}'
                t = directory/'topology'
                t.mkdir(parents=True)
                for name, value in [('physical_package_id', '0'), ('core_id', str(cpu)),
                                    ('thread_siblings_list', str(cpu))]:
                    (t/name).write_text(value)
                c = directory/'cache/index3'
                c.mkdir(parents=True)
                for name, value in [('type', 'Unified'), ('level', '3'),
                                    ('size', '32768K'), ('shared_cpu_list', '1,3')]:
                    (c/name).write_text(value)
            self.assertEqual(len(affinity.host_topology(root, {1, 3})), 2)
            self.assertEqual(len(affinity.host_topology(root, {1})), 1)
            (root/'cpu3/cache/index3/shared_cpu_list').write_text('3')
            with self.assertRaises(ValueError):
                affinity.host_topology(root, {1, 3})

    def test_qmp_pinning_rejects_running_or_wrong_count(self):
        class Qmp:
            def __init__(self, running):
                self.running = running
            def command(self, name):
                return {'running': self.running} if name == 'query-status' else []
        with self.assertRaises(RuntimeError):
            affinity.pin_vcpus(Qmp(True), None, [1], [0])
        with self.assertRaises(ValueError):
            affinity.pin_vcpus(Qmp(False), None, [1], [0])

    def test_affinity_drift_and_missing_vcpu(self):
        with tempfile.TemporaryDirectory() as temp:
            tasks = Path(temp)
            for tid, name in ((10, 'qemu'), (11, 'CPU 0/KVM'), (12, 'late-helper')):
                (tasks/str(tid)).mkdir()
                (tasks/str(tid)/'comm').write_text(name)
            masks = {10: {0, 8}, 11: {1}, 12: {1}}
            record = dict(vcpus=[{'thread-id': 11}], vcpu_cpus=[1], helper_cpus=[0, 8])
            process = SimpleNamespace(pid=10)

            def set_affinity(tid, cpus):
                masks[tid] = set(cpus)

            with patch.object(affinity, 'Path', return_value=tasks), \
                 patch.object(affinity.os, 'sched_getaffinity', side_effect=lambda tid: masks[tid]), \
                 patch.object(affinity.os, 'sched_setaffinity', side_effect=set_affinity):
                with self.assertRaisesRegex(RuntimeError, 'late-helper'):
                    affinity.verify_affinity(process, record)
                moved = affinity.pin_helpers(process, record)
                self.assertEqual([row['tid'] for row in moved], [12])
                self.assertEqual(masks[11], {1})  # Rehoming never changes vCPUs.
                self.assertEqual(len(affinity.verify_affinity(process, record)), 3)
                masks[11] = {2}
                with self.assertRaisesRegex(RuntimeError, 'CPU 0/KVM'):
                    affinity.verify_affinity(process, record)
                (tasks/'11/comm').unlink()
                (tasks/'11').rmdir()
                with self.assertRaisesRegex(RuntimeError, 'missing vCPU'):
                    affinity.verify_affinity(process, record)


if __name__ == '__main__':
    unittest.main()
