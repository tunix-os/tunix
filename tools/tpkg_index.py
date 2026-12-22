# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Rebuildable local search index for content-addressed port artifacts.

The original archive is the authority. A publisher can leave several exact
builds with different dependencies behind one source pin. Look through those
candidates before deciding that we have to build again.
"""

from concurrent.futures import ThreadPoolExecutor
import json
import sqlite3
import subprocess
import sys
import tarfile
import zlib

import tpkg


def validate_record(record):
    """Distinguish port build records from ordinary, install-only manifests."""
    if (not isinstance(record, dict) or record.get('format') != 'tpkg' or
            record.get('version') != tpkg.FORMAT or not tpkg.TOKEN.fullmatch(record['name']) or
            not isinstance(record.get('files'), dict) or not isinstance(record.get('source'), dict) or
            'target' not in record or 'kind' not in record['source'] or
            not all(tpkg.SHA256.fullmatch(record[field])
                    for field in ('source_key', 'build_key', 'selection_key', 'sdk'))):
        raise ValueError('invalid port build record')
    for entries in (record['dependency_payloads'], record.get('outputs', {})):
        if not isinstance(entries, dict) or any(
                not tpkg.TOKEN.fullmatch(name) or not tpkg.SHA256.fullmatch(key)
                for name, key in entries.items()):
            raise ValueError('invalid input or output reference')


def workspace_manifest(directory):
    """Do not infer dependencies from a stale or partially edited receipt."""
    record = json.loads((directory / 'manifest.json').read_bytes())
    validate_record(record)
    if record['name'] != directory.name:
        raise ValueError('workspace package name mismatch')
    receipt = directory / 'artifact.json'
    if receipt.exists() and json.loads(receipt.read_bytes())['manifest'] != tpkg.key(record):
        raise ValueError('workspace manifest changed')
    return record


def encode(value):
    return zlib.compress(tpkg.json_bytes(value), level=1)


def decode(value):
    return json.loads(zlib.decompress(value))


def archive_manifest(path):
    """Read only the first member. Materialization still checks the whole tar."""
    with subprocess.Popen(['zstd', '-qdc', '--', str(path)], stdout=subprocess.PIPE,
                          stderr=subprocess.DEVNULL) as process:
        try:
            with tarfile.open(fileobj=process.stdout, mode='r|') as archive:
                return tpkg.read_manifest(archive)
        finally:
            process.stdout.close()
            process.wait()


def inspect(path):
    try:
        if tpkg.file_hash(path) != path.stem:
            raise ValueError('wrong object digest')
        manifest = archive_manifest(path)
        if 'source_key' not in manifest or 'build_key' not in manifest:
            return None
        return entry(path.stem, manifest)
    except (ValueError, OSError, KeyError, TypeError, tarfile.TarError) as error:
        print(f'Ignoring unusable tpkg cache entry {path}: {error}', file=sys.stderr)
        return None


def entry(digest, manifest):
    validate_record(manifest)
    return (digest, manifest['name'], manifest['source_key'], tpkg.key(manifest['files']),
            manifest['build_key'], encode(manifest))


class Index:
    """Index immutable objects, never a workspace's mutable selection."""
    def __init__(self, cache):
        self.cache = cache
        cache.directory.mkdir(parents=True, exist_ok=True)
        self.db = sqlite3.connect(cache.directory / 'interfaces-v1.sqlite', timeout=60)
        self.db.executescript("""
            CREATE TABLE IF NOT EXISTS artifacts(
                digest TEXT PRIMARY KEY, name TEXT, source TEXT, payload TEXT,
                build TEXT, manifest BLOB NOT NULL
            );
            CREATE INDEX IF NOT EXISTS by_source ON artifacts(name,source);
            CREATE INDEX IF NOT EXISTS by_payload ON artifacts(name,payload);
            CREATE INDEX IF NOT EXISTS by_build ON artifacts(build);
            CREATE TABLE IF NOT EXISTS legacy(manifest TEXT PRIMARY KEY, metadata BLOB NOT NULL);
            CREATE TABLE IF NOT EXISTS scans(payload TEXT PRIMARY KEY, images BLOB NOT NULL);
        """)
        self.scanned = False

    def remember(self, digest, manifest):
        if 'source_key' in manifest:
            with self.db:
                self.db.execute('INSERT OR IGNORE INTO artifacts VALUES (?,?,?,?,?,?)',
                                entry(digest, manifest))

    def refresh(self):
        """Backfill archives published before this index or by other hosts."""
        if self.scanned:
            return 0
        known = {row[0] for row in self.db.execute('SELECT digest FROM artifacts')}
        new = [path for path in sorted((self.cache.directory / 'objects').glob('*.tpkg'))
               if path.stem not in known and tpkg.SHA256.fullmatch(path.stem)]
        if new:
            # Hashing/decompression runs outside the write lock. Other build
            # workspaces can publish while this snapshot is being indexed.
            with ThreadPoolExecutor() as pool:
                records = [record for record in pool.map(inspect, new) if record]
            with self.db:
                self.db.executemany('INSERT OR IGNORE INTO artifacts VALUES (?,?,?,?,?,?)', records)
        self.scanned = True
        return len(records) if new else 0

    def _find(self, where, *args):
        rows = self.db.execute('SELECT digest,manifest FROM artifacts WHERE ' + where +
                               ' ORDER BY rowid', args).fetchall()
        for digest, raw in rows:
            if self.cache.blob(digest).is_file():
                yield digest, decode(raw)

    def candidates(self, name, source):
        return self._find('name=? AND source=?', name, source)

    def payload(self, name, key):
        return next(self._find('name=? AND payload=?', name, key), None)

    def output(self, build):
        return next(self._find('build=?', build), None)

    def supplement(self, manifest):
        row = self.db.execute('SELECT metadata FROM legacy WHERE manifest=?',
                              (self._key(tpkg.key(manifest)),)).fetchone()
        return decode(row[0]) if row else None

    def save_supplement(self, manifest, metadata):
        with self.db:
            self.db.execute('INSERT OR REPLACE INTO legacy VALUES (?,?)',
                            (self._key(tpkg.key(manifest)), encode(metadata)))

    def images(self, payload):
        row = self.db.execute('SELECT images FROM scans WHERE payload=?', (self._key(payload),)).fetchone()
        return decode(row[0]) if row else None

    def save_images(self, payload, images):
        with self.db:
            self.db.execute('INSERT OR IGNORE INTO scans VALUES (?,?)', (self._key(payload), encode(images)))

    @staticmethod
    def _key(digest):
        # Bump for changes to ELF interpretation or legacy inference. The
        # immutable archive table remains usable when derived data changes.
        return 'v4:' + digest
