#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Compare production hashes against the installed e2fsprogs implementation."""
import re
import subprocess
import sys
rows = []
for seed in ('00000000-0000-0000-0000-000000000000', '01234567-89ab-cdef-0123-456789abcdef'):
    for version in range(6):
        for name in ('abc', 'x' * 255, 'éÿz', 'z' * 31, 'a' * 32, 'b' * 33):
            result = subprocess.run(['debugfs', '-R', f'dx_hash -h {version} -s {seed} {name}'],
                                    capture_output=True, check=True)
            match = re.search(rb'Hash of .* is 0x([0-9a-f]+)', result.stdout)
            if not match:
                raise RuntimeError('missing debugfs hash result')
            rows.append(f'{version} {seed.replace("-", "")} {name.encode().hex()} {match[1].decode()}')
subprocess.run([sys.argv[1]], input=('\n'.join(rows) + '\n').encode(), check=True)
