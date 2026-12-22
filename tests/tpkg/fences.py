# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise tpkg directory fences using its production WAL replay function."""
import argparse
import os
from pathlib import Path
import sqlite3
import subprocess
import tempfile
import time


def build(source, directory):
    import json
    schema = (source / 'schema.sql').read_text()
    (directory / 'schema.h').write_text('static const char tpkg_schema[] = ' + json.dumps(schema) + ';')
    binary = directory / 'replay'
    subprocess.run(['cc', '-O2', '-g', '-ffunction-sections', '-Wl,--gc-sections,--wrap=fsync',
                    '-I' + str(directory), '-I' + str(source),
                    str(Path(__file__).with_name('fence_probe.c')),
                    *(str(source / name) for name in ('transaction.c', 'support.c')),
                    '-lsqlite3', '-o', str(binary)], check=True)
    return binary, schema


def fixture(directory, schema, depth):
    root, stage = directory / 'root', directory / 'stage'
    root.mkdir()
    stage.mkdir()
    rows = []
    parents = [Path('payload')]
    for _ in range(depth):
        parents.append(parents[-1] / 'd')
    for parent in parents:
        rows.append((str(parent), 'directory', '', 0o755))
    paths = []
    for i in range(192):
        path = parents[i % len(parents)] / f'file-{i:03}'
        paths.append(path)
        (stage / str(i)).write_text(str(i))
        rows.append((str(path), 'file', str(i), 0o644))
    with sqlite3.connect(directory / 'db') as db:
        assert db.execute('PRAGMA journal_mode=WAL').fetchone()[0] == 'wal'
        db.executescript(schema)
        # Replace a signed package, install a local replacement, and remove
        # another package in the same intent. Only the signed incoming archive
        # may retain publisher authority after replay.
        for name in ('test', 'local', 'removed'):
            db.execute('INSERT INTO packages VALUES (?, ?, 0, 0)', (name, '{}'))
            db.execute('INSERT INTO outgoing VALUES (?, 0)', (name,))
            db.execute('INSERT INTO package_origin VALUES (?, ?, ?)', (name, bytes(32), '0' * 64))
        for name in ('test', 'local'):
            db.execute('INSERT INTO incoming VALUES (?, ?, 0)', (name, '{}'))
        db.execute('INSERT INTO incoming_origin VALUES (?, ?, ?)', ('test', bytes(range(32)), '1' * 64))
        db.execute('INSERT INTO pending VALUES (1)')
        db.executemany("INSERT INTO actions VALUES (?,'test',?,'','',?,?,0)", rows)
    return paths


def exercise(binary, schema, depth, cut=0, after=0):
    with tempfile.TemporaryDirectory() as tmp:
        directory = Path(tmp)
        paths = fixture(directory, schema, depth)
        def replay(index=0, side=0):
            return subprocess.run([binary, str(index), str(side)], cwd=directory,
                                  capture_output=True, text=True)
        if cut:
            assert replay(cut, after).returncode == 77
            with sqlite3.connect(directory / 'db') as db:
                assert db.execute('SELECT count(*) FROM pending').fetchone() == (1,)
                assert db.execute('SELECT count(*) FROM package_origin WHERE publisher=?', (bytes(32),)).fetchone() == (3,)
        start = time.monotonic_ns()
        result = replay()
        elapsed_ms = (time.monotonic_ns() - start) / 1e6
        assert result.returncode == 0, result.stderr
        assert replay().stdout.strip() == '0'
        for i, path in enumerate(paths):
            assert (directory / 'root' / path).read_text() == str(i)
        with sqlite3.connect(directory / 'db') as db:
            assert db.execute('SELECT count(*) FROM owned').fetchone() == (len(paths),)
            assert db.execute('SELECT count(*) FROM pending').fetchone() == (0,)
            assert db.execute('SELECT * FROM package_origin').fetchall() == [('test', bytes(range(32)), '1' * 64)]
            assert db.execute('SELECT count(*) FROM incoming_origin').fetchone() == (0,)
        return int(result.stdout), elapsed_ms


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--source', type=Path, default=Path('userspace/tools/tpkg'))
    parser.add_argument('--baseline', action='store_true')
    args = parser.parse_args()
    assert os.geteuid() == 0, 'run inside unshare -Ur for the root-owned test tree'
    with tempfile.TemporaryDirectory() as tmp:
        binary, schema = build(args.source.resolve(), Path(tmp))
        for depth in (0, 12):
            count, ms = exercise(binary, schema, depth)
            print(f'192 files, {depth + 1} payload directories: {count} fences, {ms:.2f} ms')
            if args.baseline:
                continue
            expected = range(14, 32) if depth else (2,)
            assert count in expected, count
            for cut in range(1, count + 1):
                for side in (0, 1):
                    exercise(binary, schema, depth, cut, side)
        print('PASS: destination contents, inventory and repeated replay')
