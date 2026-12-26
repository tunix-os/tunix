# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
import sys

sys.path.insert(0, '/wheels')
try:
    __import__('markupsafe._speedups')
except ImportError as exc:
    assert 'map segment' in str(exc), exc
else:
    raise AssertionError('a normal worker was able to load an unmarked DSO')
print('LX extensions: ordinary worker rejects an unmarked library', flush=True)
