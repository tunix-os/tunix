"""Record ownership of a fresh image in the native tpkg schema."""

import json
import os
from pathlib import Path
import sqlite3

import tpkg

ASSEMBLY = '.tpkg-assembly.json'
BASE = 'tunix-base'
STATE = 'var/lib/tpkg'
SCHEMA = Path(__file__).resolve().parents[1] / 'userspace/tools/tpkg/schema.sql'
TARGET = Path(__file__).with_name('tpkg-target.json')


def seed(tree, assembly, base_paths, inventory):
    """Bind reviewed assembly metadata to final image paths and bytes."""
    target = json.loads(TARGET.read_bytes())
    manifests = assembly['packages']
    if len({record['name'] for record in manifests}) != len(manifests):
        raise ValueError('duplicate image package')
    packages = [{'manifest': dict(format='tpkg', version=1, name=BASE, package_version='1',
                                 package_epoch=0, package_revision=0, files={},
                                 runtime_dependencies=[], target=target),
                 'manual': True, 'held': True}]
    for manifest in manifests:
        if manifest['name'] == BASE or manifest['target'] != target:
            raise ValueError('invalid image package identity or target')
        packages.append(dict(manifest=manifest, manual=manifest['name'] in assembly['requested'],
                             held=False))
    owned = []
    by_name = {record['name']: record for record in manifests}
    for path, entry in inventory(tree).items():
        if (entry['kind'] == 'directory' or path == STATE or path.startswith(STATE + '/')):
            continue
        candidates = assembly['owners'].get(path, [])
        owner = candidates[0] if len(candidates) == 1 and candidates[0] in by_name else BASE
        if path in base_paths:
            owner = BASE
        config = entry['kind'] == 'file' and (path.startswith('etc/') or
                 path in by_name.get(owner, {}).get('config_files', []))
        vendor = entry
        if owner != BASE:
            vendor = by_name[owner]['files'].get(path)
            if not vendor or any(vendor.get(k) != v for k, v in entry.items()
                                 if k != 'hardlink' and (k != 'sha256' or not config)):
                raise ValueError(f'image path differs from {owner} manifest: /{path}')
        owned.append(dict(path=path, name=owner, kind=entry['kind'],
                          hash=vendor.get('sha256', ''), target=entry.get('target', ''),
                          mode=entry['mode'], config=config))
    return dict(version=1, packages=packages, owned=owned)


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
