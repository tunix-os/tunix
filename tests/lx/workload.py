# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Disposable Linux reference or Tunix worker. Check SHSTK before any wheel import."""

import ctypes
import json
import os
from pathlib import Path
import sys
import threading

libc = ctypes.CDLL(None, use_errno=True)
libc.gnu_get_libc_version.restype = ctypes.c_char_p
threads_checked = set()
tunix = os.uname().release.endswith('-tunix')


def check():
    # x86-64 SYS_arch_prctl, ARCH_SHSTK_STATUS. Only SHSTK may be active.
    status = ctypes.c_ulong()
    assert libc.syscall(158, 0x5005, ctypes.byref(status)) == 0 and status.value == 1
    if tunix:
        import errno

        assert libc.syscall(158, 0x5002, 1) == -1 and ctypes.get_errno() == errno.EPERM
    # Inspect all live tasks, including the BLAS pool. The result is a
    # snapshot, not an assertion about tasks gone before the checkpoint.
    for task in Path('/proc/self/task').iterdir():
        # All Tunix tasks have a single, immutable shadow-stack policy.
        # ARCH_SHSTK_STATUS above is per-calling-thread on both kernels.
        info = Path('/proc/self/status') if tunix else task / 'status'
        lines = dict(line.split(':', 1) for line in info.read_text().splitlines())
        assert lines['x86_Thread_features'].split() == ['shstk']
        assert 'shstk' in lines['x86_Thread_features_locked'].split()
        threads_checked.add(task.name)


def exercise():
    check()
    import markupsafe
    import markupsafe._speedups
    import orjson

    if tunix:
        print('LX extensions: MarkupSafe and orjson loaded', flush=True)
    import numpy as np
    import importlib

    # Include auxiliary C modules as well as the ones eagerly imported
    # by numpy. Every measured wheel DSO must actually enter the process.
    for extension in sorted(Path('/wheels/numpy').rglob('*.so')):
        suffix = extension.name.split('.', 1)[0]
        importlib.import_module('.'.join((*extension.parent.relative_to('/wheels').parts, suffix)))
    rng = np.random.default_rng(951)
    assert np.isfinite(rng.standard_normal(256)).all()
    assert np.frompyfunc(lambda x: x * 2, 1, 1)(np.arange(4)).tolist() == [0, 2, 4, 6]
    assert markupsafe._escape_inner is markupsafe._speedups._escape_inner
    assert markupsafe.escape('<a & b>') == '&lt;a &amp; b&gt;'
    data = {'answer': [1, 2, 3], 'utf8': 'π'}
    assert orjson.loads(orjson.dumps(data)) == data
    try:
        orjson.loads(b'{')
    except orjson.JSONDecodeError:
        pass
    else:
        raise AssertionError('expected a JSON error')
    a = np.arange(256, dtype=np.float64)
    assert np.array_equal(np.eye(256) @ np.outer(a, a), np.outer(a, a))
    assert np.allclose(np.fft.ifft(np.fft.fft(a)), a)
    assert np.allclose(np.linalg.solve(np.eye(32), a[:32]), a[:32])
    check()


assert __debug__ and sys.flags.isolated and os.getuid() != 0
check()
sys.path.insert(0, '/wheels')
exercise()
# A Python thread exception does not make the process exit unsuccessfully.
# Wait for a positive completion from the worker.
completed = threading.Event()


def worker():
    exercise()
    completed.set()


thread = threading.Thread(target=worker)
thread.start()
thread.join()
assert completed.is_set()
check()
images = sorted(
    {
        line.split(None, 5)[5].strip()
        for line in Path('/proc/self/maps').read_text().splitlines()
        if 'x' in line.split()[1] and '/' in line
    }
)
assert '/usr/bin/python3.13' in images and '/lib64/ld-linux-x86-64.so.2' in images
for name in ('/markupsafe/_speedups.', '/orjson/orjson.', '/numpy/_core/_multiarray_umath.'):
    assert any(path.startswith('/wheels' + name) for path in images), name
print(
    'LX wheels '
    + json.dumps(
        dict(
            threads=len(threads_checked),
            images=images,
            kernel=os.uname().release,
            python=sys.version.split()[0],
            glibc=libc.gnu_get_libc_version().decode(),
            tunables=os.environ.get('GLIBC_TUNABLES'),
        )
    )
)
