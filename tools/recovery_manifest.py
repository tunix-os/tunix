#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Read the inventory also compiled into the immutable kernel VFS."""
from pathlib import Path
import re
import ast
import busybox_manifest

SOURCE_TREE = Path(__file__).resolve().parents[1]
MANIFEST = SOURCE_TREE / 'kernel/include/kernel/embedded_images.def'


def entries(shell, include_bash=False, disk_boot=False, disk_only_display=False):
    result = {}
    # Directory identities match the embedded VFS; parent paths are resolved in
    # declaration order rather than maintaining a second install-path table.
    directories = {'0': '', '1': 'bin', '11': 'lib'}
    enabled = True
    for line in MANIFEST.read_text().splitlines():
        line = line.strip()
        if not line or line.startswith('//'):
            continue
        if line == '#if TUNIX_BASH':
            enabled = include_bash or shell == 'bash'
            continue
        if line == '#if !TUNIX_DISPLAY_DISK_ONLY_TEST':
            enabled = not disk_only_display
            continue
        if line == '#if TUNIX_ROOT_DISK':
            enabled = disk_boot
            continue
        if line == '#else':
            enabled = not enabled
            continue
        if line == '#endif':
            enabled = True
            continue
        directory = re.fullmatch(r'DIRECTORY\(([0-9]+), [0-9]+, ([0-9]+), "([a-z0-9.-]+)"\)', line)
        if directory:
            slot, parent, name = directory.groups()
            if slot in directories or parent not in directories:
                raise ValueError(f'invalid recovery directory: {line}')
            path = '/'.join(filter(None, (directories[parent], name)))
            if path in directories.values():
                raise ValueError(f'duplicate recovery directory: {path}')
            directories[slot] = path
            continue
        match = re.fullmatch(
            r'(IMAGE|DATA|LINK|TEXT)\([0-9 +A-Z_]+, [0-9]+, ([0-9]+), "([a-z0-9.-]+)", (.*)\)', line)
        if not match:
            raise ValueError(f'unsupported recovery inventory entry: {line}')
        kind, parent, name, tail = match.groups()
        if kind == 'TEXT':
            source = ast.literal_eval(tail)
            if not isinstance(source, str) or '\0' in source:
                raise ValueError(f'invalid recovery text: {line}')
        else:
            source = re.fullmatch(r'tunix_[a-z0-9_]+, "([a-z0-9./-]+)"', tail) if kind in ('IMAGE', 'DATA') else re.fullmatch(r'"(/[a-z0-9/.-]+)"', tail)
            if not source:
                raise ValueError(f'invalid recovery source: {line}')
        if enabled:
            if parent not in directories:
                raise ValueError(f'unknown recovery parent: {line}')
            path = directories[parent] + '/' + name
            if path in result:
                raise ValueError(f'duplicate recovery path: {path}')
            result[path] = (kind, source if kind == 'TEXT' else source[1])
    if shell == 'busybox':
        for name in ['busybox', *busybox_manifest.aliases()]:
            path = 'bin/' + name
            if path in result:
                raise ValueError(f'BusyBox shadows recovery entry: {path}')
            result[path] = ('IMAGE', 'busybox.elf')
    return result
