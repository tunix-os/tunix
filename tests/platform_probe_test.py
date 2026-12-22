# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Check guest measurement completeness and trial pairing without booting a VM."""
import contextlib
import io
import json
import os
import subprocess
from pathlib import Path
import sys
import tempfile
from types import SimpleNamespace
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import platform_probe as probe
import qemu_backing


class HostPages(unittest.TestCase):
    def test_invalid_policy(self):
        with mock.patch.dict(os.environ, HOST_THP="bogus"), self.assertRaises(ValueError):
            qemu_backing.command(["qemu"])

    @unittest.skipUnless(Path("/sys/kernel/mm/transparent_hugepage").exists(), "host lacks THP")
    def test_local_opt_out(self):
        status = Path("/proc/self/status")

        def flag():
            return next(s for s in status.read_text().splitlines() if s.startswith("THP_enabled"))

        before = flag()
        with mock.patch.dict(os.environ, HOST_THP="off"):
            cmd = qemu_backing.command(["/bin/cat"])
            with subprocess.Popen(cmd, stdin=subprocess.PIPE, stdout=subprocess.PIPE) as child:
                child.stdin.write(b"ready\n")
                child.stdin.flush()
                self.assertEqual(child.stdout.readline(), b"ready\n")
                self.assertEqual(qemu_backing.snapshot(child)["THP_enabled"], "0")
                child.stdin.close()
                self.assertEqual(child.wait(), 0)
        self.assertEqual(flag(), before)


def trial(mode, ns=1):
    yield f'platform start mode={mode} workers=2 ready_us=10'
    for phase in ('ping', 'bulk', 'mixed'):
        yield (f'platform rpc mode={mode} phase={phase} workers=2 samples=10 wall_us=2 '
               f'p50_ns={ns} p95_ns=4 p99_ns=5 max_ns=6')
        yield f'platform cpu mode={mode} phase={phase} client_ns=50 worker_ns=70'
    if mode != 'linux':
        yield f'platform usage mode={mode}'
    yield f'platform verified mode={mode} workers=2'


class PlatformTests(unittest.TestCase):
    def setUp(self):
        directory = tempfile.TemporaryDirectory()
        self.addCleanup(directory.cleanup)
        self.args = SimpleNamespace(workers=2, trials=2, output=Path(directory.name),
                                    linux=False, uefi=True, memory_mib=8192, vendor='intel',
                                    vcpu_pins='1,2', helper_cpus='0', kernel='test')
        self.rows = [*trial('direct'), *trial('mediated'), *trial('mediated'), *trial('direct', 3)]

    def read(self, rows):
        with contextlib.redirect_stdout(io.StringIO()):
            probe.summary(self.args, '\n'.join(rows))
        return json.loads((self.args.output / 'summary.json').read_text())['medians']

    def test_rotating_order(self):
        results = self.read(self.rows)
        self.assertEqual(results['direct']['ping']['p50_ns'], 2)
        self.assertEqual(results['mediated']['bulk']['cpu_ns_per_rpc'], 12)

    def test_linux(self):
        self.args.linux, self.args.uefi = True, False
        self.assertEqual(set(self.read([*trial('linux'), *trial('linux')])), {'linux'})

    def test_refuse_bad_trial(self):
        for rows in (self.rows[:-1], self.rows[1:],
                     [*self.rows[:3], self.rows[2], *self.rows[3:]],
                     [line.replace('p99_ns=5', 'p99_ns=3') for line in self.rows],
                     [line.replace('worker_ns=70', 'worker_ns=0') for line in self.rows]):
            with self.assertRaises(RuntimeError):
                self.read(rows)


if __name__ == '__main__':
    unittest.main()
