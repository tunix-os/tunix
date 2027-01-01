#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2027 Tunix contributors

"""Repackage only scalable font data and notices from pinned Architecture: all inputs."""
from pathlib import Path
import json
import re
import shutil
import subprocess
import sys
import tarfile


def install(recipe, stage):
    spec = json.loads((recipe / 'package.json').read_bytes())
    name = spec['name']
    source = Path(__file__).parent
    pin, = spec['source']['files']
    notice = None
    count = 0
    # The ports fetcher already checked the archive digest. Never unpack
    # control scripts, Linux configuration, symlinks or host executables.
    with subprocess.Popen(['ar', 'p', source / pin['path'], 'data.tar.xz'],
                          stdout=subprocess.PIPE) as child:
        with tarfile.open(fileobj=child.stdout, mode='r|xz') as tar:
            for entry in tar:
                path = Path(entry.name)
                if not entry.isfile() or '..' in path.parts or path.is_absolute():
                    continue
                if path == Path('usr/share/doc') / name / 'copyright':
                    notice = tar.extractfile(entry).read().decode('utf-8')
                if path.parts[:3] != ('usr', 'share', 'fonts') or path.suffix not in ('.ttf', '.otf', '.ttc'):
                    continue
                contents = tar.extractfile(entry)
                tag = contents.read(4)
                if tag not in (b'OTTO', b'ttcf', b'\0\1\0\0'):
                    raise ValueError(f'invalid sfnt header in {path}')
                target = stage / path
                target.parent.mkdir(parents=True, exist_ok=True)
                with target.open('xb') as out:
                    out.write(tag)
                    shutil.copyfileobj(contents, out)
                target.chmod(0o644)
                count += 1
        # Finish consuming the ar member even if tar saw its end marker early.
        while child.stdout.read(65536):
            pass
        if child.wait() or not notice or not count:
            raise ValueError(f'incomplete font data or missing notice for {name}')

    licenses = stage / 'usr/share/licenses' / name
    licenses.mkdir(parents=True)
    (licenses / 'copyright').write_text(
        f"Archive: {pin['url']}\nSHA256: {pin['sha256']}\n\n" + notice)
    for ref in set(re.findall(r'/usr/share/common-licenses/([A-Za-z0-9.-]+)', notice)):
        shutil.copyfile(source / 'common' / ref, licenses / ref)
    for path in licenses.iterdir():
        path.chmod(0o644)
    for path in stage.rglob('*'):
        if path.is_dir():
            path.chmod(0o755)


if __name__ == '__main__':
    install(*map(Path, sys.argv[1:]))
