#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Check real partial links and archive entry points without executing native code."""
import argparse
from pathlib import Path
import subprocess
import tempfile

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--build-dir', type=Path, required=True)
parser.add_argument('--cc', default='gcc')
args = parser.parse_args()
root = Path(__file__).resolve().parent.parent
build = args.build_dir.resolve()
wrapper = ['python3', str(root / 'tools/native-cc.py'), '--build-dir', str(build), '--cc', args.cc]
with tempfile.TemporaryDirectory(prefix='native-link-', dir=build) as temporary:
    directory = Path(temporary)
    source = directory / 'main.c'
    source.write_text('int main(void) { return 0; }\n')
    obj = directory / 'main.o'
    subprocess.run(wrapper + ['-c', str(source), '-o', str(obj)], check=True)
    for flag in ('-r', '-Wl,-r', '-Wl,--relocatable'):
        combined = directory / 'partial.o'
        subprocess.run(wrapper + [flag, str(obj), '-o', str(combined)], check=True)
        symbols = subprocess.check_output(['nm', str(combined)], text=True)
        assert ' T main' in symbols and '_start' not in symbols and 'syscall' not in symbols
        assert 'REL (Relocatable file)' in subprocess.check_output(['readelf', '-h', str(combined)], text=True)
    archive = directory / 'libentry.a'
    subprocess.run(['ar', 'rcs', str(archive), str(obj)], check=True)
    elf = directory / 'test.elf'
    subprocess.run(wrapper + ['-L' + str(directory), '-lentry', '-o', str(elf)], check=True)
    assert not subprocess.check_output(['nm', '-u', str(elf)], text=True).strip()
    report = subprocess.check_output(['readelf', '-hlndW', str(elf)], text=True)
    assert 'DYN (Position-Independent Executable file)' in report
    assert 'IRELATIVE' in subprocess.check_output(['readelf', '-rW', str(elf)], text=True)
    assert 'SHSTK' in report and 'INTERP' not in report and '(NEEDED)' not in report
    rejected = subprocess.run(wrapper + [str(obj), '-lm', '-o', str(elf)], capture_output=True, text=True)
    assert rejected.returncode and 'no native static archive' in rejected.stderr
print('PASS: native partial links, archive entry, CET and host-library rejection')
