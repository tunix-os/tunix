#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Pinned compiler sources and exact-version, offline Cargo directory sources."""

import hashlib
import json
import os
import re
import subprocess
import tarfile
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

import tomllib
from bindings import install

ROOT = Path(__file__).resolve().parents[2]
PORT = ROOT / 'ports/rust'
PINS = json.loads((PORT / 'sources.json').read_bytes())
RUST = PINS['rust']['version']
LLVM = PINS['rust']['llvm']
RG = PINS['ripgrep']['version']
RG_SOURCE = 'ripgrep-' + RG + '-' + PINS['ripgrep']['sha256'][:20]
TARGET = 'x86_64-unknown-tunix'
HOST = 'x86_64-unknown-linux-gnu'


def digest(path):
    with path.open('rb') as f:
        return hashlib.file_digest(f, 'sha256').hexdigest()


def fetch(cache, url, sha256):
    """An existing corrupt cache entry is an error, never an implicit repin."""
    cache.mkdir(parents=True, exist_ok=True)
    path = cache / url.split('/')[-1]
    if not path.exists():
        if os.environ.get('RUST_OFFLINE') == '1':
            raise FileNotFoundError(f'offline source missing: {path}')
        with tempfile.TemporaryDirectory(dir=cache) as temp:
            output = Path(temp) / 'download'
            subprocess.run(['curl', '-fsSL', '--retry', '3', '-o', output, url], check=True)
            if digest(output) != sha256:
                raise ValueError('source checksum mismatch: ' + url)
            output.replace(path)
    elif digest(path) != sha256:
        raise ValueError('cached source checksum mismatch: ' + str(path))
    return path


def release(cache, name):
    pin = PINS[name]
    return fetch(cache, pin['url'], pin['sha256'])


def unpack(archive, dest):
    dest.mkdir(parents=True, exist_ok=True)
    with tarfile.open(archive) as f:
        f.extractall(dest, filter='data')


def checksum(crate, package_hash):
    # Cargo authenticates the *upstream* .crate via the unchanged lockfile.
    # Track each patched file separately, as cargo vendor does.
    path = crate / '.cargo-checksum.json'
    files = {
        str(p.relative_to(crate)): digest(p)
        for p in sorted(crate.rglob('*'))
        if p.is_file() and p != path
    }
    path.write_text(json.dumps(dict(files=files, package=package_hash), separators=(',', ':')))


def registry_packages(lock):
    for package in tomllib.loads(lock.read_text())['package']:
        if 'source' not in package:
            continue
        if package['source'] != 'registry+https://github.com/rust-lang/crates.io-index':
            raise ValueError('expected a pinned crates.io package: ' + package['name'])
        name = package['name']
        key = name + '-' + package['version']
        if not re.fullmatch(r'[a-zA-Z0-9_.+-]+', key) or not package.get('checksum'):
            raise ValueError('invalid registry entry: ' + key)
        yield key, name, package['checksum']


def vendor(work, cache, lock, directory):
    """Populate an isolated vendor tree. Never write into a global Cargo home."""
    directory.mkdir(parents=True, exist_ok=True)

    def stage(entry):
        key, name, sha = entry
        path = directory / key
        shared = work / 'src/vendor' / key
        if (
            shared.is_dir()
            and json.loads((shared / '.cargo-checksum.json').read_bytes())['package'] == sha
        ):
            path.symlink_to(shared.resolve(), target_is_directory=True)
        else:
            archive = fetch(cache, f'https://static.crates.io/crates/{name}/{key}.crate', sha)
            unpack(archive, directory)
            checksum(path, sha)

    with ThreadPoolExecutor(max_workers=8) as pool:
        list(pool.map(stage, registry_packages(lock)))


def cargo_config(directory):
    directory.mkdir(parents=True, exist_ok=True)
    (directory / 'config.toml').write_text(
        '[source.crates-io]\nreplace-with = "tunix-vendor"\n'
        '[source.tunix-vendor]\ndirectory = "vendor"\n[net]\noffline = true\n'
    )


# Reuse a patch only for releases on which it applies without fuzz and which
# are pinned by the Rust distribution. Other versions need their own review.
ALIASES = {
    'getrandom-0.3.3': 'getrandom-0.3.4',
    'libloading-0.8.9': 'libloading-0.9.0',
    'mio-1.1.0': 'mio-1.1.1',
    'rustix-1.1.2': 'rustix-1.1.3',
}


def apply(directory, patch):
    subprocess.run(
        [
            'patch',
            '-s',
            '-p1',
            '--batch',
            '--forward',
            '--fuzz=0',
            '--no-backup-if-mismatch',
            '-i',
            patch,
        ],
        cwd=directory,
        check=True,
    )


def prepare(src, archive, bindings):
    """Publish a complete source tree. Never expose a partially patched vendor."""
    if src.is_dir():
        return
    with tempfile.TemporaryDirectory(dir=src.parent) as tmp:
        # The Rust release contains ~200k entries. It is authenticated in
        # full before extraction, including the complete LLVM source tree.
        subprocess.run(['tar', '-xf', archive, '-C', tmp, '--no-same-owner'], check=True)
        tree = Path(tmp) / ('rustc-' + RUST + '-src')
        patches = PORT / 'patches'
        for patch in sorted(patches.glob('*.patch')):
            apply(tree, patch)
        crates = {p.stem: p for p in sorted((patches / 'crates').glob('*.patch'))}
        for alias, key in ALIASES.items():
            crates[alias] = crates[key]
        for key, patch in crates.items():
            root = tree / 'vendor' / key
            package = json.loads((root / '.cargo-checksum.json').read_bytes())['package']
            apply(root, patch)
            checksum(root, package)
        for version in ('0.2.177', '0.2.178'):
            install(tree / 'vendor' / ('libc-' + version), bindings)
        tree.rename(src)
