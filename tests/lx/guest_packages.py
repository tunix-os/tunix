# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Isolated Linux pip installs to a data grant, never the runtime."""

import os
import sqlite3
import subprocess
import venv
import sys
import runpy

import markupsafe
import markupsafe._speedups

assert markupsafe._escape_inner is markupsafe._speedups._escape_inner
assert markupsafe._speedups.__file__.startswith('/usr/lib/python3/dist-packages/')
assert markupsafe.escape('<test>') == '&lt;test&gt;'
print('Linux CPython: selective CET source rebuild passed', flush=True)
assert os.getcwd() == os.environ['HOME'] == '/work'
assert os.environ['TMPDIR'] == '/tmp' and not os.listdir('/tmp')
with open('attributes', 'wb') as f:
    os.setxattr(f.name, 'user.test', b'worker', os.XATTR_CREATE)
    assert os.listxattr(f.fileno()) == ['user.test']
    assert os.getxattr(f.name, 'user.test', follow_symlinks=False) == b'worker'
    os.removexattr(f.fileno(), 'user.test')
    assert not os.listxattr(f.name)
# Use two independent connections to the writable delegation. Exercise
# SQLite's Unix VFS record locks and shared WAL index across a snapshot.
a = sqlite3.connect("records.db")
b = sqlite3.connect("records.db")
assert a.execute("pragma journal_mode=wal").fetchone() == ("wal",)
a.execute("create table records(value text)")
a.execute("insert into records values ('first')")
a.commit()
b.execute("begin")
assert b.execute("select * from records").fetchall() == [('first',)]
a.execute("insert into records values ('second')")
a.commit()
assert b.execute("select * from records").fetchall() == [('first',)]
b.commit()
assert b.execute("select * from records").fetchall() == [('first',), ('second',)]
b.close()
assert a.execute("pragma wal_checkpoint(truncate)").fetchone() == (0, 0, 0)
a.close()
print('Linux CPython: SQLite WAL and shared snapshots passed', flush=True)

# Keep the only executable in the read-only catalog. Python selects the
# virtual environment via argv[0], even when its path is on a noexec view.
environment = '/work/env'
venv.EnvBuilder(symlinks=True, with_pip=False).create(environment)
site = environment + '/lib/python3.13/site-packages'
sys.argv = [
    'pip',
    '--isolated',
    '--disable-pip-version-check',
    'install',
    '--no-index',
    '--no-cache-dir',
    '--no-deps',
    '--no-compile',
    '--target=' + site,
    '/packaging-25.0-py3-none-any.whl',
]
try:
    runpy.run_module('pip', run_name='__main__', alter_sys=True)
except SystemExit as exc:
    if exc.code:
        raise RuntimeError(f'pip failed, exit {exc.code}')
subprocess.run(
    [
        environment + '/bin/python3.13',
        '-I',
        '-B',
        '-c',
        '''
import sys
import packaging
from packaging.version import Version
assert sys.prefix == '/work/env' and sys.base_prefix == '/usr'
assert packaging.__file__.startswith('/work/env/lib/python3.13/site-packages/')
assert Version('3.0.2') > Version('3.0.2rc1')
''',
    ],
    executable=sys.executable,
    check=True,
)
print('Linux CPython: isolated pip installed a pure wheel and imported it', flush=True)


# A distribution tool exercising locking, atomic renames, subprocesses,
# object compression, memory-mapped indexes and a directory walk.
def git(*args):
    return subprocess.check_output(
        [
            '/usr/bin/git',
            '-c',
            'maintenance.auto=false',
            '-c',
            'user.name=Linux Worker',
            '-c',
            'user.email=worker@example.invalid',
            *args,
        ],
        text=True,
        env={**os.environ, 'GIT_CONFIG_NOSYSTEM': '1', 'GIT_TERMINAL_PROMPT': '0'},
    )


git('init', '--quiet', '--template=', '--initial-branch=main', 'tree')
os.chdir('tree')
with open('contents', 'w') as document:
    document.write('Tunix Linux worker\n')
git('add', 'contents')
git('commit', '--quiet', '-m', 'first')
assert git('show', 'HEAD:contents') == 'Tunix Linux worker\n'
assert git('status', '--porcelain') == ''
print('Linux Git: init, add, commit, show and status passed', flush=True)
