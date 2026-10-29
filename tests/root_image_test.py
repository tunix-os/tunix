#!/usr/bin/env python3
"""Host data-preservation and lock refusal; no formatter or device I/O required."""
import fcntl
import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile

source = Path(__file__).resolve().parents[1] / 'tools/root_image.py'
sys.path.insert(0, str(source.parent))
spec = importlib.util.spec_from_file_location('root_image', source)
module = importlib.util.module_from_spec(spec)
spec.loader.exec_module(module)
with tempfile.TemporaryDirectory() as name:
    directory = Path(name)
    image = directory / 'root.img'
    original = b'existing user data must survive rebuilds'
    image.write_bytes(original)
    module.create(image, directory / 'missing-programs')
    assert image.read_bytes() == original
    link = directory / 'alias'
    link.symlink_to(image)
    for invalid in (link, directory, Path('/dev/null')):
        try:
            module.regular(invalid)
        except ValueError:
            pass
        else:
            raise AssertionError(f'accepted non-regular image: {invalid}')
    command = [sys.executable, str(source), 'create', '--image', str(image),
               '--programs', str(directory / 'missing-programs')]
    with Path(str(image) + '.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        assert subprocess.run(command, capture_output=True).returncode != 0
        assert image.read_bytes() == original
    assert subprocess.run(command, capture_output=True).returncode == 0
    try:
        module.check(image, True)
    except ValueError:
        pass
    else:
        raise AssertionError('accepted invalid partition table')
    assert image.read_bytes() == original
print('PASS: root image preservation, exclusive locking and non-regular/bounds refusal')
