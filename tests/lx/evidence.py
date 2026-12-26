# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Exercise the same evidence path used by administrators and the packager."""

import json
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile

tool, proof = map(Path, sys.argv[1:])


def check(path, expected):
    result = subprocess.run([tool, 'verify', '--json', path], text=True, capture_output=True)
    assert result.returncode == expected, (result.stdout, result.stderr)
    return json.loads(result.stdout) if not expected else None


evidence = check(proof, 0)
with tempfile.TemporaryDirectory(dir=tool.parent) as tmp:
    control = Path(tmp) / proof.name
    for suffix in ('.serial', '.hashes.json'):
        shutil.copyfile(
            proof.with_suffix('').with_suffix(suffix), control.with_suffix('').with_suffix(suffix)
        )
    original = proof.read_bytes()
    control.write_bytes(original)
    assert check(control, 0) == evidence
    for key in ('serial', 'measurement', 'workload', 'runtime'):
        modified = json.loads(original)
        modified[key] = '0' * 64
        control.write_text(json.dumps(modified))
        check(control, 2)
    modified = json.loads(original)
    modified['result']['images'].remove(modified['libraries'][0])
    control.write_text(json.dumps(modified))
    check(control, 2)
print('Matched Linux/Tunix evidence. Stale reports rejected. No machine approval issued.')
print('Tested graph:', evidence['measurement'])
