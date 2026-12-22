# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

from pathlib import Path
import os
import resource
import subprocess
import tempfile
import sys
import re
def oracle_byte(offset):
    index = offset % 512
    if index >= 504:
        return ((offset - index) >> (8 * (index - 504))) & 255
    return (offset ^ (offset >> 8) ^ (offset >> 20)) & 255


binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory() as directory:
    output = Path(directory) / 'sample'
    result = subprocess.run([binary, str(output), '1'], capture_output=True, check=True)
    assert b'fsbench: verified' in result.stdout
    samples = re.findall(rb'cpu_ns=(\d+)', result.stdout)
    assert len(samples) == 3 and all(int(sample) > 0 for sample in samples)
    data = output.read_bytes()
    assert len(data) == 1 << 20
    assert all(value == oracle_byte(offset)
               for offset, value in enumerate(data))
    assert subprocess.run([binary, str(output), '1'], capture_output=True).returncode == 1
    assert output.read_bytes() == data
    read = subprocess.run([binary, str(output), '1', 'read'], capture_output=True, check=True)
    assert read.stdout.count(b'read_verify_ns=') == 2 and b'write_ns=' not in read.stdout
    assert output.read_bytes() == data
    mixed = Path(directory) / 'mixed'
    result = subprocess.run([binary, str(mixed), '1', 'mixed'], capture_output=True, check=True)
    assert b'fsbench_metadata files=256' in result.stdout and b'fsbench_sync4k count=64' in result.stdout
    assert b'fsbench_aliases pairs=256 edits_ns=' in result.stdout
    assert b'fsbench_mmap pages=256' in result.stdout and b'dirty_ns=' in result.stdout
    assert b'fsbench_random pages=256' in result.stdout and not Path(str(mixed) + '.tree').exists()
    assert b'fsbench_clean count=64 fsync_ns=' in result.stdout and b'fdatasync_ns=' in result.stdout
    raw = mixed.read_bytes()
    assert len(raw) == 5 << 18
    assert all(value == oracle_byte(offset)
               for offset, value in enumerate(raw))
    missing = Path(directory) / 'missing'
    assert subprocess.run([binary, str(missing), '1', 'read'], capture_output=True).returncode == 1
    assert not missing.exists()
    bad = Path(directory) / 'corrupt'
    bad.write_bytes(bytes([data[0] ^ 1]) + data[1:])
    before = bad.read_bytes()
    assert subprocess.run([binary, str(bad), '1', 'read'], capture_output=True).returncode == 1
    assert bad.read_bytes() == before
    overwrite = Path(directory) / 'overwrite'
    subprocess.run([binary, str(overwrite), '1', 'overwrite'], capture_output=True, check=True)
    assert overwrite.read_bytes() == bytes(value ^ 0x5a for value in data)
    profiled = Path(directory) / 'profiled'
    profile = subprocess.run([binary, str(profiled), '1', 'profile'], capture_output=True, check=True)
    assert profile.stdout.count(b'read_only_ns=') == 2
    assert profile.stdout.count(b'fsbench_cpu operation=') == 8
    assert b'operation=create' in profile.stdout and b'operation=overwrite' in profile.stdout
    assert profiled.read_bytes() == bytes(value ^ 0x5a for value in data)
    for mode, marker in [('remove', b'unlink_ns='), ('orphan', b'final_close_ns='),
                         ('truncate', b'truncate_ns=')]:
        victim = Path(directory) / mode
        run = subprocess.run([binary, str(victim), '1', mode], capture_output=True, check=True)
        assert marker in run.stdout
        assert victim.exists() == (mode == 'truncate')
        if mode == 'truncate':
            assert victim.stat().st_size == 0
    # A file larger than the old limit reaches O_EXCL. It cannot replace
    # this existing file, so the test consumes no additional backing.
    assert subprocess.run([binary, str(output), '4097'], capture_output=True).returncode == 1
    assert output.read_bytes() == data
    assert subprocess.run([binary, str(output), str(1 << 24), 'mixed'],
                          capture_output=True).returncode == 2
    for size in ('0', '-1', str(1 << 43), '1x'):
        assert subprocess.run([binary, str(output), size], capture_output=True).returncode == 2
print('PASS: fsbench exact bytes, exclusive output and bounded arguments')

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from httpget_fixture import verify_storage_pattern
oracle = bytes(oracle_byte(i) for i in range(2 * 1024 * 1024 + 17))
assert verify_storage_pattern(oracle)
assert verify_storage_pattern(bytes(v ^ 0x5a for v in oracle), True)
corrupt = bytearray(oracle)
corrupt[1048576] ^= 1
assert not verify_storage_pattern(corrupt)
for origin in (4 << 30, 12 << 30, (1 << 63) - (1 << 20)):
    sector = bytes(oracle_byte(origin + i) for i in range(512))
    assert verify_storage_pattern(sector, offset=origin)
    assert not verify_storage_pattern(sector, offset=origin - (4 << 30))
    assert verify_storage_pattern(sector[:-1], offset=origin)
print('PASS: reclaim timing modes and bulk verifier match independent bytewise oracle')

binary = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix='fsbench-', dir=binary.parent) as directory:
    root = Path(directory)
    for streams in (1, 2, 4, 17):
        prefix = root / f'streams-{streams}'
        result = subprocess.run([str(binary), str(prefix), '1', 'parallel', str(streams)],
                                capture_output=True, text=True, timeout=20)
        assert result.returncode == 0 and 'fsbench_parallel: verified' in result.stdout, result
        wall = int(re.search(r'mixed_ns=(\d+)', result.stdout).group(1))
        reports = re.findall(r'fsbench_stream index=(\d+) released_ns=(\d+) opened_ns=(\d+) '
                             r'finished_ns=(\d+)', result.stdout)
        assert len(reports) == streams and result.stdout.count('fsbench: verified') == streams
        for i, fields in enumerate(reports):
            index, released, opened, finished = map(int, fields)
            assert index == i and 0 <= released <= opened <= finished <= wall
            data = Path(str(prefix) + f'.{i}').read_bytes()
            assert len(data) == 1 << 20 and verify_storage_pattern(data)
    prefix = root / 'durable'
    result = subprocess.run([str(binary), str(prefix), '1', 'parallel-sync', '3'],
                            capture_output=True, text=True, timeout=30, check=True)
    assert result.stdout.count('fsbench_sync4k count=256 ') == 3
    for index in range(3):
        data = Path(str(prefix) + f'.{index}').read_bytes()
        assert len(data) == 1 << 20 and verify_storage_pattern(data)
    prefix = root / 'failure'
    protected = Path(str(prefix) + '.0')
    protected.write_bytes(b'keep existing file')
    result = subprocess.run([str(binary), str(prefix), '1', 'parallel', '2'],
                            capture_output=True, timeout=20)
    assert result.returncode and b'fsbench_parallel: verified' not in result.stdout
    assert protected.read_bytes() == b'keep existing file'
    # Admission checks both the caller's process allowance and multiplication
    # overflow. No children or backing files may be created in these cases.
    def lower_limit():
        _, hard = resource.getrlimit(resource.RLIMIT_NPROC)
        resource.setrlimit(resource.RLIMIT_NPROC, (4, hard))
    # LSan itself forks a tracer on exit. Only this pre-allocation refusal
    # intentionally forbids even that fork for an already busy host UID.
    env = dict(os.environ, ASAN_OPTIONS=os.getenv('ASAN_OPTIONS', '') + ':detect_leaks=0')
    limited = subprocess.run([binary, str(root / 'invalid'), '1', 'parallel', '4'],
                             preexec_fn=lower_limit, capture_output=True, env=env)
    assert limited.returncode == 2 and b'process limit' in limited.stderr, limited
    assert subprocess.run([binary, str(root / 'invalid'), str(1 << 42), 'parallel', '4'],
                          capture_output=True).returncode == 2
    for value in ('0', '4294967297', '-1', '18446744073709551616'):
        result = subprocess.run([str(binary), str(root / 'invalid'), '1', 'parallel', value],
                                capture_output=True, timeout=5)
        assert result.returncode == 2
    assert not list(root.glob('invalid.*'))
print('PASS: fsbench parallel gates, exact data, refused overwrite and process and offset bounds')
