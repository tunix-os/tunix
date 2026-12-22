#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Run production C-locale matchers under host ASan/UBSan."""
import argparse
from pathlib import Path
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument('--build-dir', type=Path, default=Path('build'))
args = parser.parse_args()
root = Path(__file__).resolve().parent.parent
build = args.build_dir.resolve()
output = build / 'tests/pattern'
output.mkdir(parents=True, exist_ok=True)
base = root / 'userspace/libc/upstream/musl'
sources = list((base / 'pattern').glob('*.c')) + [base / 'string/strsep.c', base / 'string/strcasestr.c', root / 'tests/libc_pattern_test.c']
objects = []
for source in sources:
    obj = output / (source.stem + '.o')
    command = ['python3', str(root / 'tools/native-cc.py'), '--build-dir', str(build),
               '-fsanitize=address,undefined', '-include', str(base / 'compat.h'),
               '-Wno-implicit-fallthrough', '-Wno-unused-parameter', '-c', str(source), '-o', str(obj)]
    subprocess.run(command, check=True)
    objects.append(str(obj))
executable = output / 'test'
subprocess.run(['gcc', '-fsanitize=address,undefined', '-Wl,--gc-sections', *objects, '-o', str(executable)], check=True)
subprocess.run([str(executable)], check=True)
print('PASS: production fnmatch/regex/string helpers under ASan/UBSan')
