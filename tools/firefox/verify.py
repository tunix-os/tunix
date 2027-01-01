#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Check the assembled native package even when the build is a cache hit."""

from hashlib import sha256
import json
import os
from pathlib import Path
import re
import subprocess
import sys
from zipfile import ZipFile

from layout import RUNTIME, VIEW, DATA, needed

RECIPE = Path(__file__).resolve().parents[2] / 'ports/firefox-esr'


def require(test, description):
    if not test:
        raise ValueError('Firefox package: ' + description)


def patch_series():
    """Catch forgotten topic patches and stale or reordered binary builds."""
    path = RECIPE / 'patches'
    names = [line.strip() for line in (path / 'series').read_text().splitlines()
             if line.strip() and not line.lstrip().startswith('#')]
    require(sorted(names) == sorted(p.name for p in path.glob('*.patch')),
            'series must list every Firefox patch exactly once')
    return [{'name': name, 'sha256': sha256((path / name).read_bytes()).hexdigest()}
            for name in names]


def check_elf(path):
    """Inspect interpreter, CET indication and segment permissions without running target code."""
    tags = subprocess.check_output(['readelf', '-Wlnd', path], env={**os.environ, 'LC_ALL': 'C'},
                                   text=True)
    require('SHSTK' in tags, f'missing SHSTK in {path}')
    entries = [line.split() for line in tags.splitlines()
               if line.strip().startswith(('LOAD ', 'GNU_STACK '))]
    require(any(row[0] == 'GNU_STACK' for row in entries), f'missing stack flags in {path}')
    for row in entries:
        flags = ''.join(row[6:-1])
        require('E' not in flags or ('W' not in flags and row[0] != 'GNU_STACK'),
                f'unexpected executable segment in {path}')
    interp = re.findall(r'Requesting program interpreter: (.*?)\]', tags)
    require(interp == ([] if path.suffix == '.so' else ['/lib/ld-tunix.so']),
            f'unexpected interpreter in {path}')
    require(re.findall(r'\(RUNPATH\).*?\[(.*?)\]', tags) == ['$ORIGIN'],
            f'unexpected runtime search path in {path}')


def runtime_key(root, assembly, packages):
    """Identify the environment shared by the browser and JS comparison arms."""
    dependencies = {name: pkg['build_key'] for name, pkg in packages.items()
                    if name not in ('firefox-esr', 'firefox-esr-tests')}
    # The loader and libc come directly from the SDK. Identical tpkg inputs
    # can otherwise hide two different runtime builds in a comparison.
    runtime = {path: sha256((root / path).read_bytes()).hexdigest()
               for path, owners in assembly['owners'].items()
               if '@sdk' in owners and (root / path).is_file()}
    return sha256(json.dumps([dependencies, runtime], sort_keys=True).encode()).hexdigest()


def check(root, *, tests=False):
    runtime = root / RUNTIME
    recipe = json.loads((RECIPE / 'package.json').read_bytes())
    manifest = json.loads((root / '.tpkg-assembly.json').read_bytes())
    packages = {pkg['name']: pkg for pkg in manifest['packages']}
    main = packages['firefox-esr']
    require(main['package_version'] == recipe['package_version'] and
            main['package_revision'] == recipe['package_revision'], 'wrong ESR release')
    require(main['source'] == recipe['source'], 'stale application or toolchain pin')
    require(main['patches'] == patch_series(), 'stale Firefox patch series')
    features = main.get('features', {})
    options = main.get('optimization', {})
    if features.get('clang'):
        require(options.get('compiler') == 'clang' and options.get('lto') in ('thin', 'off'),
                'inconsistent Clang optimization policy')
        require(bool(options.get('cfi')) == bool(features.get('cfi')) and
                (not options.get('cfi') or options['lto'] == 'thin'), 'unexpected CFI policy')
    require({'fonts-dejavu-core', 'fonts-dejavu-mono', 'fonts-unifont',
             'fonts-noto-color-emoji'} <= packages.keys(), 'missing browser font fallback')
    browser_ops = ('worker_spawn_limited', 'confinement_get', 'network_management',
                   'fd_rights_limit', 'wait32', 'wake32', 'process_query', 'process_query_v2')
    jit_ops = ('jit_available', 'jit_reserve', 'jit_commit', 'jit_publish', 'jit_discard')
    count = 0
    for name in (('firefox-esr', 'firefox-esr-tests') if tests else ('firefox-esr',)):
        pkg = packages[name]
        require(all(pkg[k] == main[k] for k in ('package_version', 'package_revision',
                                                'source', 'patches')),
                f'{name} does not match the browser')
        require(not pkg['interfaces']['provides'], f'{name} exports private DSOs')
        requires = pkg['interfaces']['requires']['libc.so.1']
        for op in jit_ops + (browser_ops if name == 'firefox-esr' else ()):
            require(requires.get('tunix_' + op) == 'FUNC', f'{name} missing native dependency {op}')
        for path in (root / 'usr/lib' / name).iterdir():
            if path.is_file() and (path.suffix == '.so' or path.stat().st_mode & 0o111):
                check_elf(path)
                count += 1
    if tests:
        require((root / 'usr/lib/firefox-esr-tests/js').is_file(), 'missing JS shell')
        shell = packages['firefox-esr-tests']
        require(main['outputs']['firefox-esr-tests'] == shell['build_key'] and
                main.get('optimization') == shell.get('optimization'),
                'JS shell and browser are from different builds')
    for path in ('firefox', 'certutil', 'libxul.so', 'libnss3.so', 'libnspr4.so'):
        require((runtime / path).is_file(), 'missing ' + path)
    for name in ('updater', 'pingsender'):
        require(not (runtime / name).exists(), 'unexpected ' + name)

    directories = (runtime / 'worker-directories.list').read_text().splitlines()
    require(directories == ['/' + item for item in DATA], 'wrong worker directories')
    for item in DATA:
        require((root / item).is_dir() and (root / VIEW / item).is_dir(), 'missing ' + item)
    libraries = (runtime / 'worker-libraries.list').read_text().splitlines()
    require(libraries == sorted(set(libraries)) and f'/{RUNTIME}/libxul.so' in libraries,
            'incomplete or duplicate worker catalog')
    # A compatible library upgrade can introduce its own new DT_NEEDED
    # entry. Verify the installed closure without granting workers any
    # additional files or requiring them to search the parent namespace.
    names = {Path(library).name for library in libraries}
    require(len(names) == len(libraries), 'ambiguous worker library name')
    require({path.name for path in runtime.glob('*.so')} <= names, 'missing private worker DSO')
    required = set(needed(runtime / 'firefox'))
    for library in libraries:
        path = Path(library)
        installed = root / path.relative_to('/')
        require(str(path.parent) in ('/lib', '/usr/lib', '/' + RUNTIME) and
                installed.is_file(), 'missing or invalid library ' + library)
        required.update(needed(installed))
    require(required <= names, f'worker catalog missing dependencies {sorted(required - names)}')
    distribution = runtime / 'distribution'
    xpi = distribution / 'extensions/uBlock0@raymondhill.net.xpi'
    pin, = [entry for entry in recipe['source']['files'] if entry['path'].endswith('.xpi')]
    require(sha256(xpi.read_bytes()).hexdigest() == pin['sha256'], 'changed extension')
    with ZipFile(xpi) as archive:
        require(json.loads(archive.read('manifest.json'))['manifest_version'] == 2,
                'expected the full Manifest V2 extension')
    for path in (distribution / 'policies.json', runtime / 'browser/defaults/preferences/tunix.js'):
        require(path.read_bytes() == (RECIPE / path.name).read_bytes(), 'stale ' + path.name)
    print(f"Firefox {main['package_version']}: {count} native ELFs, private runtime, "
          "worker catalog, privacy preferences and pinned uBlock Origin verified.")
    result = {key: main[key] for key in ('package_version', 'package_revision', 'build_key', 'target')}
    if tests:
        result.update(optimization=main.get('optimization'),
                      runtime_key=runtime_key(root, manifest, packages))
    return result


if __name__ == '__main__':
    check(Path(sys.argv[1]))
