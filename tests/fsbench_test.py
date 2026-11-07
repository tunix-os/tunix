from pathlib import Path
import subprocess
import tempfile
import sys
import re
binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory() as directory:
    output = Path(directory) / 'sample'
    result = subprocess.run([binary, str(output), '1'], capture_output=True, check=True)
    assert b'fsbench: verified' in result.stdout
    samples = re.findall(rb'cpu_ns=(\d+)', result.stdout)
    assert len(samples) == 3 and all(int(sample) > 0 for sample in samples)
    data = output.read_bytes()
    assert len(data) == 1 << 20
    assert all(value == ((offset ^ (offset >> 8) ^ (offset >> 20)) & 255)
               for offset, value in enumerate(data))
    assert subprocess.run([binary, str(output), '1'], capture_output=True).returncode == 1
    assert output.read_bytes() == data
    read = subprocess.run([binary, str(output), '1', 'read'], capture_output=True, check=True)
    assert read.stdout.count(b'read_verify_ns=') == 2 and b'write_ns=' not in read.stdout
    assert output.read_bytes() == data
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
    for size in ('0', '-1', '4097', '1x'):
        assert subprocess.run([binary, str(output), size], capture_output=True).returncode == 2
print('PASS: fsbench exact bytes, exclusive output and bounded arguments')

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from httpget_fixture import verify_storage_pattern
oracle = bytes((i ^ (i >> 8) ^ (i >> 20)) & 255 for i in range(2 * 1024 * 1024 + 17))
assert verify_storage_pattern(oracle)
assert verify_storage_pattern(bytes(v ^ 0x5a for v in oracle), True)
corrupt = bytearray(oracle)
corrupt[1048576] ^= 1
assert not verify_storage_pattern(corrupt)
print('PASS: reclaim timing modes and bulk verifier match independent bytewise oracle')

binary = Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix='fsbench-', dir=binary.parent) as directory:
    root = Path(directory)
    for streams in (1, 2, 4):
        prefix = root / f'streams-{streams}'
        result = subprocess.run([str(binary), str(prefix), '1', 'parallel', str(streams)],
                                capture_output=True, text=True, timeout=20)
        assert result.returncode == 0 and 'fsbench_parallel: verified' in result.stdout, result
        for i in range(streams):
            data = Path(str(prefix) + f'.{i}').read_bytes()
            assert len(data) == 1 << 20 and verify_storage_pattern(data)
    prefix = root / 'failure'
    protected = Path(str(prefix) + '.0')
    protected.write_bytes(b'keep existing file')
    result = subprocess.run([str(binary), str(prefix), '1', 'parallel', '2'],
                            capture_output=True, timeout=20)
    assert result.returncode and b'fsbench_parallel: verified' not in result.stdout
    assert protected.read_bytes() == b'keep existing file'
    for value in ('0', '5', '4294967297', '-1', '18446744073709551616'):
        result = subprocess.run([str(binary), str(root / 'invalid'), '1', 'parallel', value],
                                capture_output=True, timeout=5)
        assert result.returncode == 2
    assert not list(root.glob('invalid.*'))
print('PASS: fsbench parallel gates, exact data, refused overwrite and bounded stream counts')
