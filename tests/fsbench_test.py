from pathlib import Path
import subprocess
import tempfile
import sys
binary = str(Path(sys.argv[1]).resolve())
with tempfile.TemporaryDirectory() as directory:
    output = Path(directory) / 'sample'
    result = subprocess.run([binary, str(output), '1'], capture_output=True, check=True)
    assert b'fsbench: verified' in result.stdout
    data = output.read_bytes()
    assert len(data) == 1 << 20
    assert all(value == ((offset ^ (offset >> 8) ^ (offset >> 20)) & 255)
               for offset, value in enumerate(data))
    assert subprocess.run([binary, str(output), '1'], capture_output=True).returncode == 1
    assert output.read_bytes() == data
    overwrite = Path(directory) / 'overwrite'
    subprocess.run([binary, str(overwrite), '1', 'overwrite'], capture_output=True, check=True)
    assert overwrite.read_bytes() == bytes(value ^ 0x5a for value in data)
    for size in ('0', '-1', '4097', '1x'):
        assert subprocess.run([binary, str(output), size], capture_output=True).returncode == 2
print('PASS: fsbench exact bytes, exclusive output and bounded arguments')
