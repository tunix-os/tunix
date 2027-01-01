# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Fingerprint repository sources and inputs read from a private target sysroot.

The compiler, linker, generators and install steps can all consume inputs.
Linux directory watches cover their children without changing the toolchain,
jobserver or upstream dependency-file flags. Fall back to the declared build
surface if notifications are unavailable or incomplete.
"""

from collections import deque
from contextlib import contextmanager
import ctypes
import hashlib
import json
import os
from pathlib import Path, PurePosixPath
import select
import stat
import struct
import threading

import tpkg


SDK_ADDITIONS = json.loads(Path(__file__).with_name('tpkg-sdk-additions.json').read_bytes())


def before_notice(data):
    """Replay a pre-SPDX input for compatible lookup, never for an exact build.

    Only remove the complete Tunix prologue at the start of the file, after
    an optional interpreter or XML declaration. Preserve older SPDX tags.
    """
    start = data.find(b'\n') + 1 if data.startswith((b'#!', b'<?xml ')) else 0
    for prefix, suffix in ((b'# ', b''), (b'" ', b''), (b'// ', b''), (b'<!-- ', b' -->')):
        if not data.startswith(prefix, start):
            continue
        license_id = prefix + b'SPDX-License-Identifier: GPL-2.0-or-later' + suffix + b'\n'
        credit = prefix + b'Copyright (c) 2026 Tunix contributors' + suffix + b'\n'
        if data.startswith(credit + license_id, start):
            return data[:start] + data[start + len(credit):]
        header = license_id + credit + (b'' if suffix else b'\n')
        if data.startswith(header, start):
            return data[:start] + data[start + len(header):]
    return data


def checkout_pins(root, *, recipe=False):
    """Hash a repository input as Git tracks it, independent of checkout mode.

    Keep file names, bytes, links and executable bits. Infer directories from
    their children. The first hash uses git archive's normal permissions. For
    migration, compute the other common umask and an old empty patches/ scaffold
    in the same pass. Only the first hash enters a new producer request.
    """
    entries = {}
    for item in root.rglob('*'):
        name = item.relative_to(root)
        if '.git' in name.parts or (recipe and str(name) == 'package.json'):
            continue
        mode = item.lstat().st_mode
        if stat.S_ISDIR(mode):
            continue
        if not stat.S_ISREG(mode) and not stat.S_ISLNK(mode):
            raise ValueError('unsupported source file: ' + str(item))
        entries[name] = mode
        for parent in name.parents:
            if not parent.parts or parent in entries:
                break
            entries[parent] = stat.S_IFDIR

    scaffold = PurePosixPath('patches')
    optional = recipe and scaffold not in entries
    if optional:
        entries[scaffold] = stat.S_IFDIR
    hashes = {(mask, old, previous): hashlib.sha256()
              for previous in (False, True)
              for old in ((False, True) if optional else (False,)) for mask in (0o002, 0o022)}
    for name, mode in sorted(entries.items()):
        link = stat.S_ISLNK(mode)
        directory = stat.S_ISDIR(mode)
        permissions = 0o777 if directory or mode & stat.S_IXUSR else 0o666
        tag = b'D' if directory else b'F'
        if link:
            tag = b'L' + os.fsencode(os.readlink(root / name))
        for (mask, old, _), result in hashes.items():
            if optional and name == scaffold and not old:
                continue
            bits = 0o777 if link else permissions & ~mask
            result.update(os.fsencode(name) + str(bits).encode() + tag)
        if not link and not directory:
            with (root / name).open('rb') as stream:
                # Never normalize data assets or patches. Only replay files
                # whose interpreter or source syntax recognizes this comment.
                first = True
                for block in iter(lambda: stream.read(1024 * 1024), b''):
                    source = first and (block.startswith(b'#!') or name.suffix in (
                        '.py', '.sh', '.site', '.mk', '.xml', '.vim', '.cpp', '.hpp',
                        '.h', '.c', '.qml', '.cmake') or name.name in (
                            'Makefile', 'CMakeLists.txt', 'vimrc', 'zshrc', 'aliases', 'bash.bashrc'))
                    previous = before_notice(block) if source else block
                    for (_, _, legacy), result in hashes.items():
                        result.update(previous if legacy else block)
                    first = False
    return tuple(dict.fromkeys(result.hexdigest() for result in hashes.values()))


def _destination(name, links):
    """Resolve symlinks in any component against the inventory, never the host."""
    remaining = deque(PurePosixPath(name).parts)
    resolved = []
    seen = set()
    while remaining:
        part = remaining.popleft()
        if part in ('/', '//'):
            resolved.clear()
        elif part == '..':
            if resolved:
                resolved.pop()
        else:
            path = '/'.join((*resolved, part))
            if path not in links:
                resolved.append(part)
                continue
            if path in seen:
                return None
            seen.add(path)
            remaining.extendleft(reversed(PurePosixPath(links[path]).parts))
    return '/'.join(resolved)


def _include_aliases(paths, inventories):
    """inotify reports a link's destination, not the name used to open it.

    A retargeted link can change generated code even when the old destination
    still exists. Retain all aliases of a consumed file or ancestor directory.
    """
    links = {name: entry['target'] for files in inventories
             for name, entry in files.items() if entry['kind'] == 'link'}
    if not links:
        return
    opened = paths.copy()
    for path in paths:
        opened.update(str(parent) for parent in PurePosixPath(path).parents)
    paths.update(name for name in links if _destination(name, links) in opened)


def _collect(fd, stop, directories, paths):
    event = struct.Struct('iIII')
    try:
        ready = select.poll()
        ready.register(fd, select.POLLIN)
        ready.register(stop, select.POLLIN)
        while True:
            if fd not in dict(ready.poll()):
                # The build completed. All prior opens have been queued.
                return
            data = os.read(fd, 65536)
            offset = 0
            while offset < len(data):
                watch, mask, _, length = event.unpack_from(data, offset)
                offset += event.size
                if watch not in directories or not mask & 0x20:  # overflow or watch removal
                    paths.clear()
                    paths.add(None)
                    return
                filename = os.fsdecode(data[offset:offset + length].split(b'\0', 1)[0])
                paths.add(str(directories[watch] / filename))
                offset += length
    except (OSError, ValueError, struct.error):
        paths.add(None)


@contextmanager
def observe(sysroot, records, headers):
    """Yield a set of dependency paths, or None for a conservative build."""
    inventories = [record['files'] for record in records] + [headers]
    directories = {PurePosixPath(name).parent for files in inventories
                   for name, entry in files.items() if entry['kind'] == 'file'}
    if not directories:
        yield set()
        return
    libc = ctypes.CDLL(None)
    watches = {}
    fd = -1
    try:
        fd = libc.inotify_init1(os.O_CLOEXEC)
        if fd >= 0:
            for directory in directories:
                watch = libc.inotify_add_watch(fd, os.fsencode(sysroot / directory), 0x20)  # IN_OPEN
                if watch < 0:
                    break
                watches[watch] = directory
    except AttributeError:
        pass
    if len(watches) != len(directories):
        if fd >= 0:
            os.close(fd)
        yield None
        return
    stop, signal = os.pipe()
    paths = set()
    reader = threading.Thread(target=_collect, args=(fd, stop, watches, paths))
    reader.start()
    try:
        yield paths
    finally:
        os.close(signal)
        reader.join()
        os.close(stop)
        os.close(fd)
        if None not in paths:
            _include_aliases(paths, inventories)


def _build_file(path):
    # The runtime loader resolves shared objects by basename. Their code,
    # versioned filenames and linker symlinks do not enter the consumer.
    name = PurePosixPath(path).name
    return not (name.endswith('.so') or '.so.' in name or
                path.startswith(('usr/share/doc/', 'usr/share/man/', 'usr/share/info/',
                                 'usr/share/licenses/', 'usr/share/locale/', 'usr/lib/debug/')))


def selection(files, opened):
    fallback = opened is None or None in opened
    paths = sorted(path for path, entry in files.items()
                   if entry['kind'] != 'directory' and _build_file(path) and (fallback or path in opened))
    return dict(paths=paths, digest=fingerprint(files, paths))


def capture(records, opened, declared):
    """Keep exact evidence for embedded inputs, independent of DSO imports."""
    inputs = {}
    for record in records:
        name = record['name']
        fallback = opened is None or None in opened
        if fallback and name not in declared:
            continue
        used = selection(record['files'], opened)
        if used['paths']:
            inputs[name] = used
    return inputs


def fingerprint(files, paths):
    return tpkg.key({path: files.get(path) for path in paths})


def describe(paths):
    kinds = set()
    for path in paths:
        if path.endswith(('.a', '.o')):
            kinds.add('static code')
        elif path.startswith('usr/include/'):
            kinds.add('headers')
        else:
            kinds.add('tools or data')
    return ', '.join(sorted(kinds))


def previous_headers(sysroot, files):
    """Replay reviewed SDK snapshots for binary compatibility checks only.

    Reviewed SDK additions (socket names, resolver declarations, native
    worker flags, ELF constants and BSD aliases) extend headers without
    changing an existing type, constant or inline body. Only the reviewed
    successors can stand in for their predecessors. An SDK redistribution
    must still ship the new declarations, even if binaries don't need them.
    """
    # Replay whole revisions in reverse order. Unrecognized digests never
    # acquire an alias. Keep exact SDK and redistributed headers untouched.
    # A port can include both net/if.h and the previously extended socket
    # headers. Match the SDK immediately before the interface flags first.
    for successor, predecessor in (('dns_transport', 'after'), ('interface_flags', 'after'),
                                   ('current', 'after'),
                                   ('after', 'before')):
        changed = {name: dict(files[name], sha256=pair[predecessor])
                   for name, pair in SDK_ADDITIONS.items()
                   if predecessor in pair and successor in pair
                   and files.get(name, {}).get('sha256') == pair[successor]}
        if changed:
            files = {**files, **changed}
            yield files

    # A prior tree can also predate the SPDX prologue.
    result = files.copy()
    for name, entry in files.items():
        if entry['kind'] == 'file':
            data = (sysroot / name).read_bytes()
            previous = before_notice(data)
            if previous != data:
                result[name] = dict(entry, sha256=hashlib.sha256(previous).hexdigest())
    yield result
    legacy = {name: dict(files[name], sha256=pair['legacy'])
              for name, pair in SDK_ADDITIONS.items()
              if 'legacy' in pair and files.get(name, {}).get('sha256') == pair.get('before', pair['after'])}
    if legacy:
        result = {**result, **legacy}
        yield result

    # Before the SPDX conversion a single Doxygen workaround changed the
    # comment following extern "C" in stdlib.h. Accept exactly that pair.
    name = 'usr/include/stdlib.h'
    if result.get(name, {}).get('sha256') == '584346ee5cfb54f62e9014495df06513e8c52854bc7f7c9abfee641db4f7062e':
        old = dict(result[name], sha256='ac4a5943f6fa9a92a1a9ae2079a2ad1362ec04c3596fcaa21f21eda9267f4671')
        yield {**result, name: old}
