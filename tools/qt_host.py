# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Build matching, host-only Qt generators on a source cache miss.

The target uses private Qt CMake interfaces. Reuse the recipe archive pins,
never target patches, sysroot flags or programs from DESTDIR. A binary-only
install (including a demo boot) doesn't enter this module's build path.
"""
import fcntl
import hashlib
import json
import os
import re
from pathlib import Path
import subprocess
import tarfile
import tempfile

from port_sources import fetch_file, file_digest


SCANNER_FIX = Path(__file__).resolve().parents[1] / 'ports/qt6-base/host/nullable-proxy.patch'

MODULES = {
    'qt6-base': ('qtbase', ['xcb', 'opengl', 'sql', 'widgets', 'printsupport',
                            'icu', 'wayland_client'],
                 ['libexec/' + name for name in ('moc', 'rcc', 'uic', 'syncqt', 'qtwaylandscanner')]
                 + ['bin/qdbusxml2cpp', 'bin/qdbuscpp2xml']),
    'qt6-shadertools': ('qtshadertools', [], ['bin/qsb']),
    'qt6-declarative': ('qtdeclarative', ['qml_animation', 'qml_labs'],
                        ['libexec/' + name for name in ('qmlcachegen', 'qmltyperegistrar',
                                                        'qmlimportscanner')]),
}


def specification(recipes, through):
    """Pin only generators on the dependency path of this recipe."""
    if through not in MODULES:
        raise ValueError('unknown Qt host component: ' + through)
    pins = {}
    for package in MODULES:
        recipe = json.loads((recipes / package / 'package.json').read_text())
        pin = recipe['source']
        if pin['kind'] != 'archive' or not re.fullmatch('[0-9a-f]{64}', pin['sha256']):
            raise ValueError('expected pinned Qt source archive: ' + package)
        if pins.setdefault('version', recipe['package_version']) != recipe['package_version']:
            raise ValueError('Qt host and target releases must match')
        pins[package] = dict(url=pin['url'], sha256=pin['sha256'])
        if package == through:
            break
    pins['recipe'] = file_digest(Path(__file__))
    pins['scanner'] = file_digest(SCANNER_FIX)
    return pins


def prepare(build, pins, through, jobs):
    if through not in MODULES:
        raise ValueError('unknown Qt host component: ' + through)
    # One prefix per release, shared by the successive generator builds.
    # A changed archive invalidates that module and its downstream tools.
    key = hashlib.sha256(json.dumps([pins['recipe'], pins['version'], pins['scanner'],
                                     pins['qt6-base']['sha256']]).encode()).hexdigest()[:20]
    cache = build / 'qt-host' / key
    cache.mkdir(parents=True, exist_ok=True)
    prefix = cache / 'prefix'
    env = os.environ.copy()
    for name in ('CC', 'CXX', 'CFLAGS', 'CXXFLAGS', 'LDFLAGS', 'PKG_CONFIG', 'CMAKE_PREFIX_PATH',
                 'CMAKE_TOOLCHAIN_FILE', 'PKG_CONFIG_SYSROOT_DIR', 'PKG_CONFIG_LIBDIR',
                 'QT_HOST_PATH', 'QTDIR'):
        env.pop(name, None)
    with (cache / 'lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        chain = hashlib.sha256()
        for package, (name, disabled, programs) in MODULES.items():
            pin = pins[package]
            chain.update(pin['sha256'].encode())
            fingerprint = chain.hexdigest()
            complete = cache / (name + '.complete')
            if (not complete.is_file() or complete.read_text() != fingerprint or
                    any(not os.access(prefix / p, os.X_OK) for p in programs)):
                complete.unlink(missing_ok=True)
                archive = build / 'distfiles' / (pin['sha256'] + '.tar')
                fetch_file(pin['url'], archive, pin['sha256'])
                source = cache / (name + '-src-' + pin['sha256'][:16])
                if not source.exists():
                    with tempfile.TemporaryDirectory(dir=cache) as temporary:
                        with tarfile.open(archive) as data:
                            data.extractall(temporary, filter='data')
                        unpacked = Path(temporary) / (name + '-everywhere-src-' + pins['version'])
                        # Reject null objects in the generated wrappers before
                        # libwayland sees them. No interposition or RTLD_NEXT.
                        if name == 'qtbase':
                            subprocess.run(['patch', '--batch', '--forward', '--fuzz=0', '-p1',
                                            '-i', str(SCANNER_FIX)], cwd=unpacked, check=True)
                        unpacked.rename(source)
                output = cache / (name + '-' + fingerprint[:16])
                print('Building host Qt tools:', name, flush=True)
                subprocess.run([
                    'cmake', '-S', str(source), '-B', str(output), '-G', 'Ninja',
                    '-DCMAKE_INSTALL_PREFIX=' + str(prefix), '-DCMAKE_PREFIX_PATH=' + str(prefix),
                    '-DCMAKE_BUILD_TYPE=Release', '-DCMAKE_CXX_FLAGS_RELEASE=-O2 -DNDEBUG',
                    '-DQT_BUILD_EXAMPLES=OFF', '-DQT_BUILD_TESTS=OFF', '-DQT_BUILD_DOCS=OFF',
                    *['-DFEATURE_' + feature + '=OFF' for feature in disabled],
                    *(['-DFEATURE_qtwaylandscanner=ON', '-DFEATURE_dbus=ON'] if name == 'qtbase' else []),
                ], check=True, env=env)
                subprocess.run(['ninja', '-C', str(output), *jobs, 'install'],
                               env=env, close_fds=False, check=True)
                for program in programs:
                    if not os.access(prefix / program, os.X_OK):
                        raise ValueError('Qt host build missing ' + program)
                complete.write_text(fingerprint)
            if package == through:
                break
    return prefix
