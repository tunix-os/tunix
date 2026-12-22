#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""DejaGnu exec helper for a bounded cross-compiler run in a disposable Tunix VM."""
import fcntl
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def run(argv):
    build = Path(os.getenv('TUNIX_DG_BUILD', ROOT / 'build')).resolve()
    compiler = build / 'gnu-cross/prefix/bin/x86_64-unknown-tunix-g++'
    binary = Path(argv[0]).resolve()
    # DejaGnu exports the tested compiler's in-tree search paths. They must
    # not steer either the installed cross-driver query or a host fixture build.
    environment = os.environ.copy()
    for name in ('GCC_EXEC_PREFIX', 'COMPILER_PATH', 'LIBRARY_PATH', 'CPATH',
                 'C_INCLUDE_PATH', 'CPLUS_INCLUDE_PATH', 'MAKEFLAGS', 'MFLAGS'):
        environment.pop(name, None)
    with (build / 'ports-vm.lock').open('a') as lock, tempfile.TemporaryDirectory(dir=build) as tmp:
        # Native tests may come from parallel DejaGnu jobs. Only one owns the
        # shared guest image and console. Never fall through to local execution.
        fcntl.flock(lock, fcntl.LOCK_EX)
        work = Path(tmp)
        shutil.copy2(binary, work / 'dg-program')
        with (work / 'input').open('wb') as out:
            shutil.copyfileobj(sys.stdin.buffer, out)
        # libstdc++ copies its small test inputs before invoking the board.
        # Keep each test's files writable by the ordinary guest test user.
        preparation = ''
        if os.getenv('TUNIX_DG_DATA'):
            for i, entry in enumerate(sorted(Path(os.environ['TUNIX_DG_DATA']).iterdir())):
                if not entry.is_file():
                    raise ValueError('unsupported DejaGnu board file: ' + str(entry))
                shutil.copyfile(entry, work / ('fixture-' + str(i)))
                preparation += shlex.join(['cp', '/usr/share/dg-fixture-' + str(i),
                                           './' + entry.name]) + ' || exit 125\n'
        (work / 'command').write_text(preparation +
            "printf '\\nTUNIX-DG-BEGIN\\n'\n" +
            shlex.join(['/usr/bin/dg-program', *argv[1:]]) + ' </usr/share/dg-input\n' +
            "printf '\\nTUNIX-DG-END %d\\n' \"$?\"\n")
        for name in ('libgcc_s.so.1', 'libstdc++.so.6', 'libm.so.1'):
            path = subprocess.check_output([compiler, '-print-file-name=' + name],
                                           env=environment, text=True).strip()
            shutil.copyfile(path, work / name)
        report = build / 'ports-vm/sdk-results/bios-amd-root-shell-one-disk.serial'
        with (work / 'runner.log').open('wb') as log:
            result = subprocess.run([sys.executable, 'tools/sdk_guest_test.py', '--build-dir', build,
                                     '--dg-work', work], cwd=ROOT, env=environment,
                                    stdout=log, stderr=subprocess.STDOUT)
        if result.returncode:
            print((work / 'runner.log').read_bytes()[-2000:].decode(errors='replace'), file=sys.stderr)
            return 125
        transcript = report.read_bytes().replace(b'\r\n', b'\n')
        match = re.search(rb'\nTUNIX-DG-BEGIN\n(.*?)\nTUNIX-DG-END ([0-9]+)\n', transcript, re.S)
        if not match:
            return 125
        sys.stdout.buffer.write(match[1])
        return int(match[2])


if __name__ == '__main__':
    sys.exit(run(sys.argv[1:]))
