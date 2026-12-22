# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Host checks for comparable D-Bus benchmark results."""
from contextlib import redirect_stdout
from io import StringIO
import json
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import dbus_fixture as fixture
import dbus_report as report


def samples(mode, workload=fixture.WORKLOAD):
    rows = []
    for test, sizes in workload.items():
        for n in sizes:
            row = dict(mode=mode, test=test, n=n)
            if test == 'links':
                row['active'] = n if mode == 'direct' else 0
            else:
                row.update(ns=n * 10000, p50=100, p95=250, p99=300, max=400,
                           app=n * 500, echo=n * 500, broker=n * 1000, rss=1048576)
                if mode == 'direct':
                    row.update(tx=n * 100, rx=n * 50)
            rows.append(row)
    return rows


class Reports(unittest.TestCase):
    def test_trace(self):
        rows = fixture.parse_benchmark(
            'unrelated\n'
            'dbus-perf direct active n=4096 ns=2500 sys=0 tx=123 rx=123\r\n'
            'dbus-links mediated n=128 active=0\n')
        self.assertEqual(rows[0]['rx'], 123)
        self.assertEqual(rows[1]['test'], 'links')

    def test_reject_partial_and_fallback(self):
        for mode in ('direct', 'mediated', 'linux-daemon', 'linux-broker'):
            rows = samples(mode)
            fixture.validate_run(rows, mode)
            with self.assertRaises(RuntimeError):
                fixture.validate_run(rows[:-1], mode)
            with self.assertRaises(RuntimeError):
                fixture.validate_run(rows + rows[:1], mode)
            next(r for r in rows if r['test'] == 'links')['active'] = 1
            with self.assertRaises(RuntimeError):
                fixture.validate_run(rows, mode)

    def test_active_peer_contract(self):
        for mode in ('direct', 'mediated'):
            rows = samples(mode)
            for row in rows:
                if row['test'] != 'links':
                    row['sys'] = row['n']
            active = next(r for r in rows if r['test'] == 'active')
            active['sys'] = 0 if mode == 'direct' else active['n']
            fixture.validate_run(rows, mode)
            active['sys'] = 1 if mode == 'direct' else 0
            with self.assertRaisesRegex(RuntimeError, 'active peer'):
                fixture.validate_run(rows, mode)
            del active['sys']
            with self.assertRaisesRegex(RuntimeError, 'missing syscall'):
                fixture.validate_run(rows, mode)

    def test_sweep(self):
        rows = samples('direct', fixture.SWEEP)
        fixture.validate_run(rows, 'direct', fixture.SWEEP)
        values = report.sweep_metrics(rows)
        self.assertEqual(values['1 B p50, µs'], 0.1)
        self.assertEqual(values['262144 B p99, µs'], 0.3)
        for invalid in (rows[:-1], rows + rows[:1], [dict(rows[0], tx=0), *rows[1:]]):
            with self.assertRaises(RuntimeError):
                fixture.validate_run(invalid, 'direct', fixture.SWEEP)

    def test_metrics(self):
        rows = samples('direct')
        for row in rows:
            for counter in ('sys', 'io', 'copied', 'waits', 'wakes'):
                for i, prefix in enumerate(('', 'b_', 'e_')):
                    row[prefix + counter] = i * row['n']
        values = report.metrics(rows)
        self.assertEqual(values['Syscalls per echo'], 3)
        self.assertEqual(values['64 B echo, total CPU µs/call'], 2.0)
        self.assertEqual(values['Depth 64, thousands of calls/s'], 100)

    def test_placement(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            guest = root / 'guest'
            guest.mkdir()
            files = [guest / 'samples.json', root / 'linux-broker.json']
            files[0].write_text(json.dumps(samples('mediated') + samples('direct')))
            files[1].write_text(json.dumps(samples('linux-broker')))
            (guest / 'test.affinity.json').write_text('{"vcpu_cpus":[1,2]}')
            host = root / 'linux-broker.affinity.json'
            host.write_text('{"cpus":[2,1]}')
            with redirect_stdout(StringIO()) as out:
                report.summarize(files)
            self.assertIn('linux-broker (1)', out.getvalue())
            host.write_text('{"cpus":[1,9]}')
            with self.assertRaises(ValueError):
                report.summarize(files)


if __name__ == '__main__':
    unittest.main()
