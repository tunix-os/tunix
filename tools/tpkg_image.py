# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Record ownership of a fresh image in the native tpkg schema."""

import json
import os
from pathlib import Path
import re
import sqlite3
import tempfile

import tpkg
import port_notices
import tpkg_abi

ASSEMBLY = '.tpkg-assembly.json'
BASE = 'tunix-base'
CORE = 'tunix-core'
DRIVERS = 'tunix-drivers-base'
TOOLS = 'tunix-tools'
SYSTEM_PACKAGES = {BASE, CORE, DRIVERS, TOOLS}
STATE = 'var/lib/tpkg'
SCHEMA = Path(__file__).resolve().parents[1] / 'userspace/tools/tpkg/schema.sql'
TARGET = Path(__file__).with_name('tpkg-target.json')


def system_versions(programs):
    header = programs.parent / 'generated/tunix_build_version.h'
    values = dict(re.findall(r'^#define (TUNIX_\w+_VERSION) "([^"]+)"$', header.read_text(), re.M))
    version = values['TUNIX_BUILD_VERSION']
    return version, values.get('TUNIX_BASE_VERSION', version.partition('-')[0])


def native_owners(recovery):
    tools = {'process.elf', 'power.elf', 'httpget.elf', 'nic-info.elf', 'compat-run.elf', 'devctl.elf'}
    owners = {}
    for path, (_, source) in recovery.items():
        if path.startswith('usr/libexec/drivers/') and path.endswith('-drv'):
            owners[path] = DRIVERS
            owners[path + '.record'] = DRIVERS
        elif path.startswith('lib/firmware/i915/'):
            owners[path] = DRIVERS
        elif source in tools or path in ('bin/poweroff', 'usr/share/pci.ids'):
            owners[path] = TOOLS
    for name in ('getfacl', 'setfacl'):
        owners['bin/' + name] = TOOLS
    return owners


def system_manifest(name, version, target, dependencies=(), **metadata):
    return dict(format='tpkg', version=tpkg.FORMAT,
                **tpkg.identity(dict(name=name, package_version=version)),
                target=target, runtime_dependencies=list(dependencies), files={}, **metadata)


def seed(tree, assembly, base_paths, inventory, *, version, api, native, linked=None):
    """Bind reviewed assembly metadata to final image paths and bytes."""
    target = json.loads(TARGET.read_bytes())
    manifests = assembly['packages']
    if len({record['name'] for record in manifests}) != len(manifests):
        raise ValueError('duplicate image package')
    system = {
        CORE: system_manifest(CORE, version, target, provides=['tunix-system-api=' + api],
                              interfaces=tpkg_abi.runtime_interface(tree / 'lib/libc.so.1')),
        DRIVERS: system_manifest(DRIVERS, version, target, ['tunix-system-api=' + api]),
        TOOLS: system_manifest(TOOLS, version, target, ['tunix-system-api=' + api]),
    }
    standard = [name for name in ('e2fsprogs', 'dosfstools')
                if any(record['name'] == name for record in manifests)]
    system[BASE] = system_manifest(BASE, version, target, [*system, *standard])
    packages = [dict(manifest=manifest, manual=name == BASE, held=name == CORE)
                for name, manifest in system.items()]
    for manifest in manifests:
        if manifest['name'] in SYSTEM_PACKAGES or manifest['target'] != target:
            raise ValueError('invalid image package identity or target')
        packages.append(dict(manifest=manifest, manual=manifest['name'] in assembly['requested'],
                             held=False))
    owned = []
    by_name = {record['name']: record for record in manifests}
    # Include the metapackage's copyright in its archive too. Keep core
    # notices in the installed ownership database alongside the boot payload.
    notices = {}
    for name in system:
        notice = port_notices.project(name)
        if name == CORE and linked and linked.is_file():
            # Link the notices of the actual static library providers, even
            # when the image has no corresponding development packages.
            notice += '\n\n' + port_notices.read_text(linked)
        notices[port_notices.install(tree, name, notice)] = name
    entries = inventory(tree)
    for path, entry in entries.items():
        if (entry['kind'] == 'directory' or path == STATE or path.startswith(STATE + '/')):
            continue
        candidates = assembly['owners'].get(path, [])
        owner = candidates[0] if len(candidates) == 1 and candidates[0] in by_name else CORE
        if path in base_paths:
            owner = native.get(path, CORE)
        owner = notices.get(path, owner)
        config = entry['kind'] == 'file' and (path.startswith('etc/') or
                 path in by_name.get(owner, {}).get('config_files', []))
        vendor = entry
        if owner in by_name:
            vendor = by_name[owner]['files'].get(path)
            if not vendor or any(vendor.get(k) != v for k, v in entry.items()
                                 if k != 'hardlink' and (k != 'sha256' or not config)):
                raise ValueError(f'image path differs from {owner} manifest: /{path}')
        elif owner in (TOOLS, DRIVERS, BASE):
            files = system[owner]['files']
            # Archive links only within an owner's payload. Independent copies
            # of a shared inode are sufficient when ownership differs.
            files[path] = {key: value for key, value in entry.items()
                           if key != 'hardlink' or value in files}
            for parent in Path(path).parents:
                if parent != Path('.'):
                    files.setdefault(str(parent), entries[str(parent)])
        owned.append(dict(path=path, name=owner, kind=entry['kind'],
                          hash=vendor.get('sha256', ''), target=entry.get('target', ''),
                          mode=entry['mode'], config=config))
    return dict(version=1, packages=packages, owned=owned)


def archive_system_packages(tree, record, directory):
    """Export portable system payloads. Core itself ships in the boot image."""
    directory.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='system-packages-', dir=directory) as staging:
        outputs = []
        for entry in record['packages']:
            manifest = entry['manifest']
            name = manifest['name']
            if name not in (BASE, TOOLS, DRIVERS):
                continue
            archive = Path(staging) / f"{name}-{manifest['package_version']}.tpkg"
            tpkg.pack(archive, manifest, tree)
            outputs.append(archive)
        for archive in outputs:
            archive.replace(directory / archive.name)


def write_database(tree, record):
    directory = tree / STATE
    for component in (tree / 'var/lib', directory):
        if component.is_symlink():
            raise ValueError('image package state directory must not be a symlink')
        component.mkdir(exist_ok=True)
    # mkdir(parents=True) uses the caller umask for intermediate directories.
    (tree / 'var/lib').chmod(0o755)
    directory.chmod(0o755)
    path = directory / 'installed.db'
    fd = os.open(path, os.O_CREAT | os.O_EXCL | os.O_RDWR, 0o600)
    os.close(fd)
    db = sqlite3.connect(path)
    try:
        db.executescript(SCHEMA.read_text())
        if db.execute('PRAGMA journal_mode=WAL').fetchone() != ('wal',):
            raise ValueError('could not enable WAL on image package database')
        with db:
            db.executemany('INSERT INTO packages VALUES(?,?,?,?)',
                           [(p['manifest']['name'], tpkg.json_bytes(p['manifest']).decode(),
                             p['manual'], p['held']) for p in record['packages']])
            db.executemany('INSERT INTO owned VALUES(:path,:name,:kind,:hash,:target,:mode,:config)',
                           record['owned'])
        db.execute('PRAGMA wal_checkpoint(TRUNCATE)')
    finally:
        db.close()
    for suffix in ('-wal', '-shm'):
        if os.path.lexists(str(path) + suffix):
            raise ValueError('image database still has a SQLite sidecar')
