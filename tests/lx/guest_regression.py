# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Run unmodified CPython suites against the actual guest interpreter."""

import pathlib
import unittest

# multiprocessing's spawn context imports this module in the child.
if __name__ == '__main__':
    suites = pathlib.Path('/regressions').read_text().split()
    runner = unittest.TextTestRunner(verbosity=1)
    passed = skipped = 0
    failures = []
    for name in suites:
        print(f'Linux CPython: test_{name}', flush=True)
        tests = unittest.defaultTestLoader.loadTestsFromName('test.test_' + name)
        result = runner.run(tests)
        if not result.wasSuccessful() or result.testsRun <= len(result.skipped):
            failures.append(name)
        passed += result.testsRun - len(result.skipped)
        skipped += len(result.skipped)
    assert not failures, failures
    print(
        f'Linux CPython: upstream regressions passed ({passed} run, {skipped} skipped)', flush=True
    )
