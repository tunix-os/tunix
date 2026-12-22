#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Verify preserved native xattrs using e2fsprogs, never a host mount."""
from pathlib import Path
import subprocess
import sys
import tempfile

image = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix='tunix-xattr-') as temporary:
    for inode, expected in [('acl', b'unrelated attribute value ' * 8),
                            ('sub', b'inline metadata'),
                            ('acl-shared', b'unrelated attribute value ' * 8)]:
        output = Path(temporary) / inode
        subprocess.run(['debugfs', '-R', f'ea_get -f {output} /{inode} user.keep', str(image)],
                       check=True, capture_output=True)
        assert output.read_bytes() == expected, inode
print('PASS: e2fsprogs reads preserved inline, external and shared-block attributes')
