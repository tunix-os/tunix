# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Read-only checks of staged Tunix programs and shared libraries."""
import os
import subprocess


def readelf(path, *options):
    return subprocess.check_output(['readelf', '--wide', *options, str(path)], text=True,
                                   env=dict(os.environ, LC_ALL='C'))


def check_image(path):
    report = readelf(path, '--program-headers', '--dynamic', '--notes')
    if '(HASH)' not in report and '(GNU_HASH)' not in report:
        raise SystemExit(f'{path} lacks a dynamic symbol index')
    for marker in ('SHSTK', 'GNU_RELRO', 'GNU_STACK', 'BIND_NOW'):
        if marker not in report:
            raise SystemExit(f'{path} lacks {marker}')
    for line in report.splitlines():
        if any(tag in line for tag in ('TEXTREL', '(RUNPATH)', '(RPATH)')):
            raise SystemExit(f'{path} has unsupported dynamic entry {line.strip()}')
        fields = line.split()
        if fields and fields[0] in ('LOAD', 'GNU_STACK'):
            flags = ''.join(fields[6:-1])
            if 'E' in flags and (fields[0] == 'GNU_STACK' or 'W' in flags):
                raise SystemExit(f'{path} has unsafe segment {line.strip()}')


def check_imports(path, required):
    # The guest can pass functional tests even when a port has silently switched
    # to its generic Unix fallback. Verify the native paths survived linking.
    report = readelf(path, '--dyn-syms')
    imports = {row[7] for row in map(str.split, report.splitlines())
               if len(row) >= 8 and row[6] == 'UND'}
    missing = set(required) - imports
    if missing:
        raise SystemExit(f'{path} lacks native imports {sorted(missing)}')
