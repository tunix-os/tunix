#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Qualify the Linux wrappers and the exact archives used by native guests."""

import argparse
import json
import os
import shlex
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools/rust'))

from bootstrap import check_image, output  # noqa: E402
from packages import SPLITS, cached_archives, dependencies  # noqa: E402
from sources import PINS, TARGET, registry_packages, release  # noqa: E402

from ports import Ports  # noqa: E402


def sources(scratch):
    os.environ['RUST_OFFLINE'] = '1'
    try:
        release(scratch, 'rust')
    except FileNotFoundError:
        (scratch / Path(PINS['rust']['url']).name).write_bytes(b'unverified')
    else:
        raise AssertionError('missing pinned source accepted')
    try:
        release(scratch, 'rust')
    except ValueError as corrupt:
        assert 'checksum mismatch' in str(corrupt)
    else:
        raise AssertionError('corrupt source accepted')


def cache(args, scratch):
    # Do not damage the real cache while testing incomplete publication or a
    # libc change. All authority comes from the current provider interfaces.
    packages = args.base / 'packages'
    saved = json.loads((packages / 'index.json').read_bytes())
    key = saved['inputs']
    index = scratch / 'index.json'
    for path in packages.glob('*.tpkg'):
        (scratch / path.name).hardlink_to(path)
    index.write_text(json.dumps(saved))
    providers = dependencies(args.sdk, args.packages)
    assert len(cached_archives(scratch, key, providers)) == len(SPLITS)
    assert not cached_archives(scratch, key + '-other', providers)
    name = next(iter(saved['archives']))
    good = saved['archives'].pop(name)
    index.write_text(json.dumps(saved))
    assert not cached_archives(scratch, key, providers)
    saved['archives'][name] = '0' * len(good)
    index.write_text(json.dumps(saved))
    assert not cached_archives(scratch, key, providers)
    saved['archives'][name] = good
    index.write_text(json.dumps(saved))
    libc = providers['@runtime']['provides']['libc.so.1']
    libc['unrelated_extension'] = 'FUNC'
    assert cached_archives(scratch, key, providers)
    del libc['malloc']
    assert not cached_archives(scratch, key, providers)


def portable(args, scratch):
    """Install from removable media, then rebuild the selection from the cache alone."""
    sdk = args.packages.parent / 'sdk'
    if not (sdk / 'sdk.json').is_file():
        # An override can provide the target libraries without the matching
        # image builder's SDK. The package-level checks above still apply.
        return
    store = scratch / 'cache'
    missing = str(scratch / 'absent')

    def resolve(name, action='runtime'):
        build = Ports(scratch / name, sdk, cache=store)
        shutil.copytree(
            args.packages / 'libgcc-s1', build.build / 'packages/libgcc-s1', symlinks=True
        )
        build.execute(action, ['ripgrep'], binary_only=True)
        return build.resolver.choices['ripgrep']

    with patch.dict(os.environ, RUST_PRODUCTS=missing, RUST_CROSS_DIR=missing):
        try:
            resolve('empty')
        except ValueError as error:
            assert 'no compatible Rust package for ripgrep' in str(error)
        else:
            raise AssertionError('missing Rust package accepted')
        with patch.dict(os.environ, RUST_PRODUCTS=str(scratch)):
            planned = resolve('plan', 'plan')
            archive = store / 'objects' / (planned.digest + '.tpkg')
            assert not archive.exists()
            restored = resolve('portable')
            assert restored.archive and not archive.samefile(restored.archive)
        cached = resolve('offline')
        assert cached.archive is None and cached.digest == restored.digest == planned.digest


def project(args, scratch):
    helper = args.base / 'bin/vendor-tunix'
    lock = ROOT / 'tests/rust/Cargo.lock'
    export = scratch / 'export'
    config = Path(output(helper, lock, export))
    assert config == export / '.cargo/config.toml'
    for key, _, checksum in registry_packages(lock):
        source = export / 'vendor' / key
        assert not source.is_symlink()
        assert json.loads((source / '.cargo-checksum.json').read_bytes())['package'] == checksum
    assert next((export / 'vendor').glob('libc-*/src/tunix.rs')).is_file()
    assert subprocess.run([helper, lock, export], capture_output=True).returncode != 0
    bad = scratch / 'broken.lock'
    bad.write_text(lock.read_text().replace('registry+https://', 'git+https://'))
    rejected = scratch / 'rejected'
    assert subprocess.run([helper, bad, rejected], capture_output=True).returncode != 0
    assert not rejected.exists()
    return config


def wrappers(args, scratch):
    compiler = args.base / 'bin/rustc-tunix'
    cargo = args.base / 'bin/cargo-tunix'
    cfg = set(output(compiler, '--print', 'cfg').splitlines())
    assert {'unix', 'target_os="tunix"', 'panic="unwind"', 'target_pointer_width="64"'} <= cfg
    features = 'aes adx avx2 bmi1 bmi2 fma lzcnt movbe pclmulqdq sha xsavec xsaveopt'
    assert {f'target_feature="{f}"' for f in features.split()} <= cfg

    # Invoke the wrappers from outside the checkout's source directories.
    # The final application and SDK documentation must use the Tunix target.
    flags = [
        '-j',
        str(args.jobs),
        '--manifest-path',
        ROOT / 'tests/rust/Cargo.toml',
        '--frozen',
        '--target-dir',
        scratch,
    ]
    config = project(args, scratch)
    subprocess.run(
        [cargo, '--config', config, 'build', '--release', *flags], cwd=scratch, check=True
    )
    app = scratch / TARGET / 'release/rust-runtime'
    (libc,) = (app.parent / 'deps').glob('libc-*.d')
    assert str(config.parent.parent / 'vendor/libc-') in libc.read_text()
    check_image(app)
    assert '/lib/ld-tunix.so]' in output('readelf', '-Wl', app)
    subprocess.run(
        [cargo, 'doc', '--no-deps', '-p', 'tunix', '-p', 'tunix-sys', *flags],
        cwd=scratch,
        check=True,
    )
    for crate in ('tunix', 'tunix_sys'):
        assert (scratch / TARGET / 'doc' / crate / 'index.html').stat().st_size
    # Test the runner with a nonexistent executable. No target program may
    # be executed on Linux, even if the runner is accidentally removed.
    variable = 'export CARGO_TARGET_X86_64_UNKNOWN_TUNIX_RUNNER='
    (setting,) = [s for s in cargo.read_text().splitlines() if s.startswith(variable)]
    (runner,) = shlex.split(setting.removeprefix(variable))
    refusal = subprocess.run([runner, '/only-on-tunix'], text=True, capture_output=True)
    assert refusal.returncode == 126 and 'Run this target on Tunix:' in refusal.stderr


if __name__ == '__main__':
    # The outer Make jobserver descriptors are not inherited by Python.
    for variable in ('MAKEFLAGS', 'MFLAGS', 'CARGO_MAKEFLAGS'):
        os.environ.pop(variable, None)
    parser = argparse.ArgumentParser(description=__doc__)
    for item in ('base', 'sdk', 'packages'):
        parser.add_argument(item, type=lambda name: Path(name).resolve())
    parser.add_argument('--jobs', type=int, default=len(os.sched_getaffinity(0)))
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(dir=args.base) as directory:
        scratch = Path(directory)
        sources(scratch)
        cache(args, scratch)
        portable(args, scratch)
        wrappers(args, scratch)
    print('PASS: Rust offline sources, compiled interfaces, package reuse and cross wrappers')
