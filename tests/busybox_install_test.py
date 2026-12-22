#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise the production applet installer on disposable host staging trees."""
from pathlib import Path
import subprocess
import os
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / 'tools'))
import busybox_manifest

with tempfile.TemporaryDirectory() as temporary:
    directory = Path(temporary)
    source = directory / 'busybox.elf'
    source.write_bytes(b'dummy executable bytes')
    source.chmod(0o6755)
    target = directory / 'bin'
    target.mkdir()
    busybox_manifest.install(source, target)
    names = ['busybox', *busybox_manifest.aliases()]
    assert sorted(p.name for p in target.iterdir()) == sorted(names)
    inode = (target / 'busybox').stat().st_ino
    for name in names:
        info = (target / name).stat()
        assert info.st_ino == inode and info.st_nlink == len(names)
        assert info.st_mode & 0o7777 == 0o755
        assert (target / name).read_bytes() == source.read_bytes()
    try:
        busybox_manifest.install(source, target)
    except ValueError:
        pass
    else:
        raise AssertionError('overwrote existing installation')
    # Even dangling symlinks count as conflicts; never follow them on install.
    conflict = directory / 'conflict'
    conflict.mkdir()
    (conflict / 'sh').symlink_to(directory / 'absent')
    try:
        busybox_manifest.install(source, conflict)
    except ValueError:
        assert not (conflict / 'busybox').exists()
    else:
        raise AssertionError('accepted alias collision')
    header = directory / 'generated/applets.inc'
    subprocess.run([sys.executable, str(ROOT / 'tools/busybox_manifest.py'),
                    '--header', str(header)], check=True)
    assert header.read_text() == ''.join('"' + name + '",\n' for name in names)
# Legacy runners pass BASH=0; their keytest profiles must not silently turn into
# shell boots when the no-argument default changes.
environment = {k: v for k, v in os.environ.items()
               if k not in ('BASH', 'BUSYBOX', 'MAKEFLAGS', 'MFLAGS', 'MAKEOVERRIDES')}
makefile = 'include mk/config.mk\nshow:\n\t@echo $(BUSYBOX) $(BASH) $(INIT_SHELL)\n'
for options, expected in [([], '1 0 busybox'), (['BASH=1'], '0 1 bash'),
                          (['BASH=0'], '0 0 keytest'), (['BUSYBOX=0'], '0 0 keytest'),
                          (['BASH=0', 'BUSYBOX=1'], '1 0 busybox')]:
    result = subprocess.run(['make', '--no-print-directory', '-f', '-', 'show', *options],
                            cwd=ROOT, input=makefile, text=True, capture_output=True,
                            env=environment, check=True)
    assert result.stdout.strip() == expected, result.stdout
result = subprocess.run(['make', '--no-print-directory', '-f', '-', 'show', 'BASH=1', 'BUSYBOX=1'],
                        cwd=ROOT, input=makefile, text=True, capture_output=True, env=environment)
assert result.returncode and 'Select either' in result.stderr
print('PASS: reviewed BusyBox aliases, shared inode, non-setuid modes and conflict refusal')
