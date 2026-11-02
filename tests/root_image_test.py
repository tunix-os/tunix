#!/usr/bin/env python3
"""Host data-preservation and lock refusal; no formatter or device I/O required."""
import fcntl
import importlib.util
from pathlib import Path
import subprocess
import sys
import tempfile
import struct
from unittest.mock import patch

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
    # A successful read-only fsck need not clear an unclean shutdown marker.
    # Reject it without altering the image; repair must actually produce clean
    # media before the copied volume is written back.
    disk = bytearray(module.FIRST + 4096)
    disk[510:512] = b'\x55\xaa'
    disk[450] = 0x83
    struct.pack_into('<II', disk, 454, module.FIRST // 512, 8)
    struct.pack_into('<HH', disk, module.FIRST + 1024 + 56, 0xef53, 0)
    image.write_bytes(disk)
    with patch.object(module.subprocess, 'run', return_value=subprocess.CompletedProcess([], 0)):
        for repair in (False, True):
            try:
                module.check(image, repair)
            except RuntimeError as error:
                assert 'not clean' in str(error)
            else:
                raise AssertionError('accepted an unclean filesystem after successful fsck')
            assert image.read_bytes() == disk
    def repaired(command):
        assert command[:2] == ['e2fsck', '-fy']
        with Path(command[2]).open('r+b') as volume:
            volume.seek(1024 + 58)
            volume.write(b'\x01\x00')
        return subprocess.CompletedProcess(command, 1)
    with patch.object(module.subprocess, 'run', side_effect=repaired):
        module.check(image, True)
    disk[module.FIRST + 1024 + 58] = 1
    assert image.read_bytes() == disk
    with patch.object(module.subprocess, 'run', return_value=subprocess.CompletedProcess([], 0)):
        module.check(image)
print('PASS: root image preservation, exclusive locking, clean-state checks and non-regular/bounds refusal')
