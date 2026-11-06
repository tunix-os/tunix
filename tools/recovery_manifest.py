#!/usr/bin/env python3
"""Read the inventory also compiled into the immutable kernel VFS."""
from pathlib import Path
import re
import busybox_manifest

MANIFEST = Path(__file__).resolve().parents[1] / 'kernel/include/kernel/embedded_images.def'


def entries(shell, include_bash=False):
    result = {}
    enabled = True
    for line in MANIFEST.read_text().splitlines():
        line = line.strip()
        if not line or line.startswith('//'):
            continue
        if line == '#if TUNIX_BASH':
            enabled = include_bash or shell == 'bash'
            continue
        if line == '#endif':
            enabled = True
            continue
        match = re.fullmatch(
            r'(IMAGE|LINK)\([0-9 +A-Z_]+, [0-9]+, (1|11), "([a-z0-9.-]+)", (.*)\)', line)
        if not match:
            raise ValueError(f'unsupported recovery inventory entry: {line}')
        kind, parent, name, tail = match.groups()
        source = re.fullmatch(r'tunix_[a-z_]+, "([a-z0-9.-]+)"', tail) if kind == 'IMAGE' else re.fullmatch(r'"(/[a-z0-9/.-]+)"', tail)
        if not source:
            raise ValueError(f'invalid recovery source: {line}')
        if enabled:
            path = ('bin/' if parent == '1' else 'lib/') + name
            if path in result:
                raise ValueError(f'duplicate recovery path: {path}')
            result[path] = (kind, source[1])
    if shell == 'busybox':
        for name in ['busybox', *busybox_manifest.aliases()]:
            path = 'bin/' + name
            if path in result:
                raise ValueError(f'BusyBox shadows recovery entry: {path}')
            result[path] = ('IMAGE', 'busybox.elf')
    return result
