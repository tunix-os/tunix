#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Publish a new immutable tpkg repository snapshot."""

import argparse
import json
from pathlib import Path
import shutil
import subprocess
import tarfile
import tempfile

import tpkg
import tpkg_abi


def read_manifest(archive):
    with subprocess.Popen(['zstd', '-qdc', '--', str(archive)], stdout=subprocess.PIPE) as process:
        with tarfile.open(fileobj=process.stdout, mode='r|') as payload:
            member = payload.next()
            if (member is None or not member.isfile() or member.name != '+MANIFEST.json'
                    or not 0 < member.size <= 16 << 20):
                raise ValueError(f'invalid package manifest in {archive}')
            raw = payload.extractfile(member).read()
        while process.stdout.read(65536):
            pass
        if process.wait():
            raise ValueError(f'invalid zstd archive {archive}')
    text = raw.decode()
    manifest = json.loads(text)
    if manifest.get('version') != tpkg.FORMAT or manifest.get('format') != 'tpkg':
        raise ValueError(f'unsupported package manifest in {archive}')
    return text, manifest


def publish(destination, private_key, archives, supplements=None):
    """Sign one catalog, binding any legacy supplements to exact objects."""
    destination = destination.resolve()
    if destination.exists():
        raise FileExistsError(destination)
    with tempfile.TemporaryDirectory(prefix='tpkg-repo-', dir=destination.parent) as work:
        snapshot = Path(work) / 'snapshot'
        objects = snapshot / 'objects'
        objects.mkdir(parents=True)
        packages = {}
        pending = dict(supplements or {})
        for archive in archives:
            text, manifest = read_manifest(archive)
            digest = tpkg.file_hash(archive)
            identity = tuple(manifest[k] for k in
                             ('name', 'package_epoch', 'package_version', 'package_revision'))
            if identity in packages:
                raise ValueError(f'duplicate package identity {identity}')
            if manifest['target'] != json.loads(
                    Path(__file__).with_name('tpkg-target.json').read_bytes()):
                raise ValueError(f'incompatible package target in {archive}')
            if 'interfaces' in manifest:
                tpkg_abi.validate(manifest['interfaces'])
            target = objects / (digest + '.tpkg')
            shutil.copyfile(archive, target)
            if tpkg.file_hash(target) != digest:
                raise ValueError(f'archive changed while copying {archive}')
            packages[identity] = dict(manifest=text, sha256=digest, size=target.stat().st_size)
            if digest in pending:
                if 'interfaces' in manifest:
                    raise ValueError('catalog cannot override an archive interface')
                contract = pending.pop(digest)
                tpkg_abi.validate(contract)
                packages[identity]['interfaces'] = contract
        if pending:
            raise ValueError('unmatched archive interface supplement')
        catalog = snapshot / 'catalog.json'
        catalog.write_bytes(tpkg.json_bytes(
            dict(version=1, packages=[packages[key] for key in sorted(packages)])))
        signature = snapshot / 'catalog.sig'
        subprocess.run(['openssl', 'pkeyutl', '-sign', '-rawin', '-inkey', str(private_key),
                        '-in', str(catalog), '-out', str(signature)], check=True)
        if signature.stat().st_size != 64:
            raise ValueError('catalog requires an Ed25519 key')
        snapshot.rename(destination)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('destination', type=Path)
    parser.add_argument('private_key', type=Path)
    parser.add_argument('archives', nargs='+', type=Path)
    args = parser.parse_args()
    publish(args.destination, args.private_key, args.archives)
