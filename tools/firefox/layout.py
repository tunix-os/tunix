#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Construct the read-only worker view and the exact Firefox DSO catalog."""

from pathlib import Path
import re
import subprocess

RUNTIME = 'usr/lib/firefox-esr'
VIEW = 'usr/share/firefox-esr/worker-root'
# No supervisor home, session bus, global /tmp, network config or devices.
DATA = (RUNTIME, 'etc/fonts', 'usr/share/fonts', 'usr/share/fontconfig',
        'usr/share/glib-2.0', 'usr/share/gtk-3.0')


def needed(path):
    tags = subprocess.check_output(['readelf', '-W', '-d', path], text=True)
    return re.findall(r'\(NEEDED\).*?\[([^\]]+)\]', tags)


def view(root: Path, sysroot: Path):
    """Resolve the actual link closure, plus runtime-loaded NSS/codec DSOs.

    Absolute source names are resolved again by the supervisor at launch.
    Neither a child-selected directory nor a scan of all installed libraries
    can extend that worker's image catalog.
    """
    runtime = root / RUNTIME
    for destination in (*DATA, 'tmp', 'dev'):
        mount = root / VIEW / destination
        mount.mkdir(parents=True, exist_ok=True)
        (mount / '.mountpoint').touch()
    (runtime / 'worker-directories.list').write_text(''.join(f'/{p}\n' for p in DATA))
    private = {p.name: p for p in runtime.glob('*.so')}
    catalog = {f'/{RUNTIME}/{name}' for name in private}
    queue = [*private.values(), runtime / 'firefox']
    while queue:
        for name in needed(queue.pop()):
            if name in private:
                continue
            if '/' in name or not name:
                raise ValueError(f'unexpected DT_NEEDED name {name!r}')
            path = next((p for p in (Path('lib') / name, Path('usr/lib') / name)
                         if (sysroot / p).is_file()), None)
            if not path:
                raise FileNotFoundError(name)
            key = '/' + str(path)
            if key not in catalog:
                catalog.add(key)
                queue.append(sysroot / path)
    (runtime / 'worker-libraries.list').write_text(''.join(p + '\n' for p in sorted(catalog)))
    return catalog
