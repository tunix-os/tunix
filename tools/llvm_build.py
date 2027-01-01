# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2027 Tunix contributors
"""Build the pinned Tunix Clang once, separately from native package selection."""

import fcntl
import json
import os
from pathlib import Path
import re
import shutil
import subprocess

import tpkg

ROOT = Path(__file__).resolve().parents[1]
TOOLS = ROOT / 'tools/llvm'
ROOT_BUILD = ROOT / 'build/llvm'


def inputs(ports):
    """Binary cache lookup requires the recipe and patches, never a populated host slot."""
    source = ports.source_inputs(*ports.recipe('llvm'))
    return dict(source=source.key, builder=tpkg.file_hash(TOOLS / 'host.sh'))


def jobs():
    match = re.search(r'(?:^| )-j([0-9]+)', os.environ.get('MAKEFLAGS', ''))
    return match[1] if match else '1'


def source(ports):
    """Share the immutable source snapshot across cross and native builds."""
    host = prepare(ports)
    tree = host.parent / 'src'
    if not tree.is_dir():
        # Binary builders may have pruned the prepared sources.
        type(ports)(host.parents[2]).prepare('llvm')
    return tree.resolve(strict=True)


def prepare(ports):
    """Serialize publishers. Keep different compiler revisions in independent slots."""
    spec = inputs(ports)
    for name in ('clang-22', 'clang++-22'):
        path = shutil.which(name)
        if not path:
            raise ValueError('missing LLVM bootstrap compiler: ' + name)
        spec[name] = tpkg.file_hash(Path(path))
    base = Path(os.environ.get('LLVM_DIR') or ROOT_BUILD).resolve()
    work = base / 'slots' / tpkg.key(spec)[:20]
    work.mkdir(exist_ok=True, parents=True)
    host = work / 'host'
    receipt = work / 'tools.json'
    with (work / '.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if receipt.exists():
            saved = json.loads(receipt.read_bytes())
            if (saved['inputs'] == spec and all((host / name).is_file() and
                    tpkg.file_hash(host / name) == digest for name, digest in saved['files'].items())):
                return host
            receipt.unlink()
        source, _ = type(ports)(base).prepare('llvm')
        if not (work / 'src').is_symlink():
            (work / 'src').symlink_to(source)
        subprocess.run([TOOLS / 'host.sh', work, jobs()], cwd=ROOT, check=True)
        files = {str(path.relative_to(host)): tpkg.file_hash(path)
                 for path in [*(host / 'bin').iterdir(), *(host / 'lib').glob('*.so.*')]
                 if path.is_file() and not path.is_symlink()}
        tmp = receipt.with_suffix('.new')
        tmp.write_text(json.dumps(dict(inputs=spec, files=files), sort_keys=True) + '\n')
        tmp.replace(receipt)
    return host


if __name__ == '__main__':
    import ports
    print(prepare(ports.Ports(os.environ.get('LLVM_DIR') or ROOT_BUILD)))
