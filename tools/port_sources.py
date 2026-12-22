# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Shared immutable download cache for legacy and recipe-based native ports."""
import hashlib
from pathlib import Path
import shutil
import tempfile
import urllib.request


def file_digest(path):
    with path.open('rb') as stream:
        return hashlib.file_digest(stream, 'sha256').hexdigest()


def fetch_file(url, path, expected):
    """Reuse verified bytes; publish a download only after checksum validation."""
    if path.exists():
        if file_digest(path) != expected:
            raise ValueError('cached source checksum mismatch: ' + str(path))
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(dir=path.parent, delete=False) as output:
        pending = Path(output.name)
        try:
            with urllib.request.urlopen(url, timeout=60) as response:
                shutil.copyfileobj(response, output)
            output.close()
            if file_digest(pending) != expected:
                raise ValueError('download checksum mismatch: ' + url)
            pending.replace(path)
        finally:
            pending.unlink(missing_ok=True)
