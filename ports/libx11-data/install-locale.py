#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Install the libX11 nls data using its upstream preprocessing rules."""

from pathlib import Path
import re
import shutil
import subprocess
import sys


LOCALE_DIR = '/usr/share/X11/locale'


def preprocess(source):
    # Process bytes so historical non-UTF-8 Compose tables retain their encoding.
    data = subprocess.check_output(['cpp', '-traditional', '-undef', '-P', '-DWCHAR32=1', '-'],
                                   input=source.read_bytes())
    data = re.sub(rb'(?m)^([ \t]*)XCOMM\b', rb'\1#', data)
    data = re.sub(rb'(?m)^([ \t]*)XHASH', rb'\1#', data)
    data = re.sub(rb'(?m)@@$', rb'\\', data)
    data = data.replace(b'X11_LOCALEDATADIR', LOCALE_DIR.encode('ascii'))
    return b''.join(line + b'\n' for line in data.split(b'\n') if line)


def install(nls, root):
    destination = root / LOCALE_DIR.lstrip('/')
    destination.mkdir(parents=True, exist_ok=True)
    for name in ('compose.dir', 'locale.alias', 'locale.dir'):
        index = preprocess(nls / (name + '.pre'))
        # As in nls/Makefile.am, put the legacy colon-free index first and
        # retain the original colon-delimited records for compatible readers.
        legacy = re.sub(rb'(?m)^([^#\s][^\s:]*):', rb'\1', index)
        legacy = re.sub(rb'(?m)^[^#\n][^\n]*[ \t][^\n]*:[^\n]*\n', b'', legacy)
        (destination / name).write_bytes(legacy + index)

    for objects in sorted(nls.glob('*/XI18N_OBJS')):
        locale = destination / objects.parent.name
        locale.mkdir()
        shutil.copyfile(objects, locale / objects.name)
        for name in ('Compose', 'XLC_LOCALE'):
            (locale / name).write_bytes(preprocess(objects.parent / (name + '.pre')))


if __name__ == '__main__':
    install(Path(sys.argv[1]), Path(sys.argv[2]))
