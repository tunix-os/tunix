# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Pinned foreign sources, shared by reference and compatibility fixtures."""

import hashlib
import io
from pathlib import Path
import shutil
import tempfile
import urllib.request
import zipfile

FIXTURES = Path(__file__).resolve().parents[2] / 'tests/lx'


def digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def pinned(target, url, expected):
    """Verify the bytes we actually parse, including on a cache hit."""
    cached = target.is_file()
    if cached:
        data = target.read_bytes()
    else:
        with urllib.request.urlopen(url, timeout=60) as response:
            data = response.read()
    if hashlib.sha256(data).hexdigest() != expected:
        raise ValueError('digest mismatch for ' + target.name)
    if not cached:
        with tempfile.TemporaryDirectory(dir=target.parent) as tmp:
            partial = Path(tmp) / 'download'
            partial.write_bytes(data)
            partial.replace(target)
    return data


def wheels(cache, destination):
    """Only the project-pinned archives may enter the reference workload."""
    cache.mkdir(exist_ok=True)
    hashes = {}
    for line in (FIXTURES / 'wheels.txt').read_text().splitlines():
        if not line or line.startswith('#'):
            continue
        expected, url = line.split()
        target = cache / Path(url).name
        data = pinned(target, url, expected)
        hashes[target.name] = expected
        with zipfile.ZipFile(io.BytesIO(data)) as archive:
            for member in archive.infolist():
                if member.is_dir():
                    continue
                name = Path(member.filename)
                if name.is_absolute() or '..' in name.parts or str(name) != member.filename:
                    raise ValueError('invalid wheel member path')
                path = destination / name
                path.parent.mkdir(parents=True, exist_ok=True)
                with archive.open(member) as source, path.open('xb') as output:
                    shutil.copyfileobj(source, output)
    return hashes
