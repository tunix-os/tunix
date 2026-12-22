# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Production fixed-point flow allocator versus independent exact CPU-cut oracle."""
from fractions import Fraction as F
from pathlib import Path
import itertools
import random
import subprocess
import sys
sys.path.insert(0, str(Path(__file__).resolve().parent.parent / 'tools'))
from scheduler_model import feasible_rates
from scheduler_flow import feasible_rates_flow
rng = random.Random(18207)
cases = [(3, [1, 2, 5], masks) for masks in itertools.product(range(1, 8), repeat=3)]
for _ in range(1000):
    cpus, count = rng.randrange(1, 9), rng.randrange(1, 17)
    cases.append((cpus, [rng.randrange(1, 65537) for _ in range(count)],
                  [rng.randrange(1, 1 << cpus) for _ in range(count)]))
for _ in range(10):
    cases.append((16, [rng.randrange(1, 65537) for _ in range(64)],
                  [rng.randrange(1, 65536) for _ in range(64)]))
for _ in range(4):
    cases.append((32, [rng.randrange(1, 65537) for _ in range(128)],
                  [rng.choice([1 << rng.randrange(32), 0xffff, 0xffff0000, 0xffffffff])
                   for _ in range(128)]))
source = ''.join(f'{len(weights)} {(1 << cpus)-1} ' +
                 ' '.join(f'{w} {m}' for w, m in zip(weights, masks)) + '\n'
                 for cpus, weights, masks in cases)
result = subprocess.run([sys.argv[1], '--oracle'], input=source, text=True, capture_output=True, check=True)
rows = result.stdout.splitlines()
assert len(rows) == len(cases)
worst = F(0)
for (cpus, weights, masks), row in zip(cases, rows):
    rates = [F(int(v), 1 << 32) for v in row.split()]
    exact = (feasible_rates if cpus <= 8 else feasible_rates_flow)(weights, masks, cpus)
    assert len(rates) == len(weights)
    for a, b in zip(rates, exact):
        error = abs(a-b)
        worst = max(worst, error)
        assert error <= F(128, 1 << 32), (cpus, weights, masks, a, b)
    subsets = range(1, 1 << cpus) if cpus <= 16 else [rng.randrange(1, 1 << cpus) for _ in range(4096)]
    for subset in subsets:
        # Exhaustive capacity check is a test only; never used in the kernel.
        assert sum(r for r,m in zip(rates,masks) if m & subset == m) <= subset.bit_count()
print(f'Shared rates: {len(cases)} exact comparisons passed; maximum observed rate error={float(worst):.12g}')
