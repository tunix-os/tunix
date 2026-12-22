# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Compare H2 flow allocation with an independent exhaustive affinity oracle."""
import itertools
from pathlib import Path
import random
import sys
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'tools'))
from scheduler_flow import capacity_cut, feasible_rates_flow
from scheduler_model import feasible_rates, SharedEEVDF, SharedEntity


class FlowTests(unittest.TestCase):
    def test_exhaustive_three_cpu_affinity(self):
        for masks in itertools.product(range(1, 8), repeat=3):
            self.assertEqual(feasible_rates_flow([1, 2, 5], masks, 3),
                             feasible_rates([1, 2, 5], masks, 3))

    def test_random_weights_and_overlapping_cuts(self):
        rng = random.Random(820173)
        for _ in range(600):
            cpus = rng.randrange(1, 9)
            count = rng.randrange(1, 17)
            weights = [rng.randrange(1, 65537) for _ in range(count)]
            masks = [rng.randrange(1, 1 << cpus) for _ in weights]
            stats = {}
            rates = feasible_rates_flow(weights, masks, cpus, stats)
            self.assertEqual(rates, feasible_rates(weights, masks, cpus),
                             (cpus, weights, masks))
            self.assertLessEqual(stats['filling_rounds'], count)
            self.assertLessEqual(stats['flow_calls'], count * (count + cpus + 1))

    def test_largest_tight_cut(self):
        flow, tasks, processors = capacity_cut([1, 1], [1, 2], 3)
        self.assertEqual((flow, tasks, processors), (2, {0, 1}, {0, 1}))

    def test_sixteen_cpu_capacity_and_permutation(self):
        # Separate pinned bottlenecks, overlapping masks and unrestricted work.
        rng = random.Random(46377)
        weights = [rng.randrange(1, 65537) for _ in range(64)]
        masks = [1 << (i % 4) if i < 24 else 0xff if i < 40 else 0xffff
                 for i in range(64)]
        rates = feasible_rates_flow(weights, masks, 16)
        self.assertEqual(sum(rates), 16)
        self.assertTrue(all(0 < r <= 1 for r in rates))
        self.assertEqual(capacity_cut(rates, masks, 16)[0], 16)
        order = list(range(64))
        rng.shuffle(order)
        permuted = feasible_rates_flow([weights[i] for i in order],
                                       [masks[i] for i in order], 16)
        self.assertEqual(permuted, [rates[i] for i in order])

    def test_reconfigurations_match_shared_oracle(self):
        rng = random.Random(9452)
        def tasks():
            return [SharedEntity(i, i + 1, 7, request=2) for i in range(6)]
        reference = SharedEEVDF(3, tasks())
        flow = SharedEEVDF(3, tasks(), rate_allocator=feasible_rates_flow)
        for _ in range(100):
            index = rng.randrange(6)
            weight, mask = rng.randrange(1, 30), rng.randrange(1, 8)
            for model in (reference, flow):
                task = model.tasks[index]
                model.reconfigure(task, weight=weight, mask=mask)
                if task.active:
                    model.block(task)
                else:
                    model.wake(task)
                model.run(model.time + 2)
            self.assertEqual(reference.time, flow.time)
            for a, b in zip(reference.tasks, flow.tasks):
                self.assertEqual(vars(a), vars(b))
            self.assertEqual(reference.previous, flow.previous)

    def test_admission(self):
        self.assertEqual(feasible_rates_flow([], [], 16), [])
        for weights, masks, cpus in [([0], [1], 1), ([1], [0], 1),
                                     ([1], [2], 1), ([1], [], 1),
                                     ([1], [1], 0), ([1], [1], 65)]:
            with self.assertRaises(ValueError):
                feasible_rates_flow(weights, masks, cpus)


if __name__ == '__main__':
    unittest.main()
