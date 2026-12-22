# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Build a self-contained copyright file for each independently installable output."""

from pathlib import Path
import re

ROOT = Path(__file__).resolve().parents[1]
NOTICE = re.compile(r'(?:copying|copyright|licen[cs]e|licensing|notice|artistic|ofl|patents|'
                    r'gpl|lgpl|unlicense)(?:[._-]|\d|$)', re.I)


def read_text(path):
    """Some older releases still ship Latin-1 copyright files."""
    data = path.read_bytes()
    if b'\0' in data or not data.strip():
        raise ValueError(f'invalid copyright text: {path}')
    try:
        return data.decode('utf-8')
    except UnicodeDecodeError:
        return data.decode('latin-1')


def collect(recipe, spec, source, payload):
    """Read notices before splitting. A -dev or -dbg may outlive its parent."""
    name = recipe['name']
    origin = spec.get('url') or spec.get('path') or spec['kind']
    sections = [f'Upstream-Name: {name}\nSource: {origin}']
    if 'sha256' in spec:
        sections[0] += '\nSource-SHA256: ' + spec['sha256']
    texts = {}

    def add(label, path):
        texts.setdefault(read_text(path), label)

    # Recipes already stage component-specific notices here, including data
    # licenses and exceptions which a top-level COPYING alone would miss.
    licenses = payload / 'usr/share/licenses'
    if licenses.resolve().is_relative_to(payload.resolve()):
        for path in sorted(licenses.rglob('*')):
            if path.is_file() and not path.is_symlink() and path.stat().st_size:
                add(str(path.relative_to(payload)), path)
    if spec['kind'] in ('archive', 'local'):
        for path in sorted(source.iterdir()):
            if path.is_file() and not path.is_symlink() and NOTICE.match(path.name):
                add(path.name, path)
    if spec['kind'] == 'archive':
        if name in ('sqlite', 'sqlite-doc'):
            sections.append('SQLite is in the public domain. See https://sqlite.org/copyright.html')
        elif not texts:
            raise ValueError(f'{name}: stage upstream notices under usr/share/licenses/')
        for filename in ('AUTHORS', 'AUTHORS.md'):
            path = source / filename
            if path.is_file() and not path.is_symlink() and path.stat().st_size:
                add(filename, path)
    elif spec['kind'] == 'local' and not texts:
        if not origin.startswith(('userspace/', 'tests/', 'toolchain/', 'ports/tunix-')):
            raise ValueError(f'{name}: missing upstream copyright material')
        sections.append(project(name))
    elif not texts:
        raise ValueError(f'{name}: missing product license')
    if name == 'c-ray':
        # The 1.1 release carries the grant in c-ray-mt.c, without a COPYING file.
        sections.append('c-ray-mt\nCopyright (C) 2006 John Tsiombikas <nuclear@siggraph.org>\n'
                        'License: GPL-2.0-or-later')
    if name == 'tunix-wayland-protocols':
        sections.append('The tunix-buffer-v1.xml protocol is separately licensed under MIT.')
    sections.extend(f'--- {label} ---\n{text}' for text, label in texts.items())
    return '\n\n'.join(sections)


def project(name):
    """Original Tunix code and notices for components shipped with the system."""
    paths = ['LICENSE']
    if name == 'tunix-core':
        paths += ['third_party/uacpi/LICENSE', 'third_party/lz4/LICENSE',
                  'third_party/monocypher/LICENCE.md', 'third_party/freebsd-ext2/COPYRIGHT',
                  'userspace/libc/upstream/musl/COPYRIGHT', 'third_party/unicode/LICENSE']
        if (ROOT / 'busybox/LICENSE').is_file():
            paths.append('busybox/LICENSE')
    elif name == 'tunix-drivers-base':
        paths += ['third_party/i915/LICENSE.i915', 'third_party/rtl8169/LICENSE.firmware']
    elif name in ('tunix-compositor', 'tunix-compositor-trace'):
        paths.append('third_party/unicode/LICENSE')
    sections = ['Tunix original code\nCopyright (c) 2026 Tunix contributors\n'
                'License: GPL-2.0-or-later']
    # Retain the upstream grants for code adapted in place. The imported
    # headers contain their own authors, conditions and disclaimers.
    imported = []
    if name == 'tunix-core':
        imported = ['kernel/crypto/fortuna.cpp', 'kernel/fs/ext2_hash.cpp',
                    'kernel/fs/ext2_htree.cpp', 'kernel/fs/ext2_index_mutation.cpp',
                    'kernel/drivers/display/intel_clock.hpp',
                    'userspace/services/display/edid/timing_tables.hpp']
        imported.extend(sorted((ROOT / 'userspace/services/network').rglob('*.hpp')))
    elif name == 'tunix-tools':
        imported = ['userspace/tools/sntp.cpp']
        sections.append(read_text(ROOT / 'data/pci/pci.ids').split('# Vendors,', 1)[0])
    for item in imported:
        path = ROOT / item
        prefix = read_text(path).removeprefix('#pragma once').lstrip()
        # A single file can carry several adjacent grants (e.g. TCP recovery).
        header = re.match(r'(?:(?:/\*.*?\*/|//[^\n]*)\s*)*', prefix, re.S)[0].rstrip()
        if 'copyright' in header.lower() and 'Tunix contributors' not in header:
            sections.append(f'--- {path.relative_to(ROOT)} ---\n{header}')
    sections.extend(f'--- {path} ---\n{read_text(ROOT / path)}' for path in paths)
    return '\n\n'.join(sections)


def install(root, name, notice):
    """Create real directories and a regular 0644 file without following package links."""
    if not re.fullmatch('[a-z0-9][a-z0-9+_.-]*', name):
        raise ValueError('invalid copyright owner: ' + name)
    directory = root
    for part in ('usr', 'share', 'doc', name):
        directory /= part
        if directory.is_symlink():
            raise ValueError(f'unsafe copyright path: {directory}')
        if not directory.exists():
            directory.mkdir()
            directory.chmod(0o755)
    path = directory / 'copyright'
    with path.open('x', encoding='utf-8') as output:
        output.write(f'Package: {name}\n{notice.rstrip()}\n')
    path.chmod(0o644)
    return str(path.relative_to(root))
