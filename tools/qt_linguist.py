# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Build the opt-in Qt translation compiler for the build host only."""

import fcntl
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile

from port_sources import file_digest


def specification(qt, recipe, inputs):
    if qt['version'] != recipe['package_version']:
        raise ValueError('Qt translation tools and host Qt must match')
    return dict(source=inputs.key, helper=file_digest(Path(__file__)), qt=qt)


def prepare(build, pins, source, prefix, jobs):
    """Publish only a tested host lrelease. Existing Qt users need no new generator."""
    key = hashlib.sha256(json.dumps(pins, sort_keys=True).encode()).hexdigest()
    cache = build / 'qt-linguist' / key
    cache.mkdir(parents=True, exist_ok=True)
    program = cache / 'lrelease'
    with (cache / 'lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if os.access(program, os.X_OK):
            return program
        env = os.environ.copy()
        for name in ('CC', 'CXX', 'CFLAGS', 'CXXFLAGS', 'LDFLAGS', 'PKG_CONFIG', 'CMAKE_PREFIX_PATH',
                     'CMAKE_TOOLCHAIN_FILE', 'PKG_CONFIG_SYSROOT_DIR', 'PKG_CONFIG_LIBDIR',
                     'QT_HOST_PATH', 'QTDIR'):
            env.pop(name, None)
        with tempfile.TemporaryDirectory(dir=cache) as tmp:
            subprocess.run(['cmake', '-S', str(source), '-B', tmp, '-G', 'Ninja',
                            '-DCMAKE_PREFIX_PATH=' + str(prefix), '-DCMAKE_BUILD_TYPE=Release',
                            '-DTUNIX_TRANSLATION_TOOLS=ON'], env=env, check=True)
            subprocess.run(['ninja', '-C', tmp, *jobs, 'lrelease'], env=env, check=True)
            binary = Path(tmp) / 'lrelease'
            subprocess.run([str(binary), '-version'], env=env, check=True)
            binary.replace(program)
    return program
