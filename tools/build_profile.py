# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Capture adjacent build flag stamps for reproducible native VM benchmarks."""
from pathlib import Path
import shlex


def capture(disk):
    build = Path(disk).resolve().parent.parent
    result = {'user_lto': None, 'kernel_lto': None}
    for name, path in [('userspace', build / 'userspace/flags'), ('kernel', build / 'kernel/flags')]:
        flags = path.read_text() if path.is_file() else None
        result[name + '_flags'] = flags
        if flags is None:
            continue
        for flag in shlex.split(flags):
            if name == 'userspace':
                if flag == '-flto' or flag.startswith('-flto='):
                    result['user_lto'] = True
                elif flag == '-fno-lto':
                    result['user_lto'] = False
            elif flag in ('KERNEL_LTO=0', 'KERNEL_LTO=1'):
                result['kernel_lto'] = flag.endswith('1')
    return result
