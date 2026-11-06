"""The diagnostic observer must reject layout drift and always resume the VM."""
import sys
from pathlib import Path
from unittest.mock import MagicMock, patch
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
import storage_metrics as metrics

for symbol, valid in [
    ('ffffffff80200000 0000000000000070 b _ZN6kernel5cache12_GLOBAL__N_1L8activityE', True),
    ('ffffffff80200000 0000000000000048 b _ZN6kernel5cache12_GLOBAL__N_1L8activityE', False),
    ('0000000000200000 0000000000000070 b _ZN6kernel5cache12_GLOBAL__N_1L8activityE', False),
    ('', False),
]:
    with patch.object(metrics.subprocess, 'run', return_value=MagicMock(stdout=symbol)):
        try:
            assert metrics.address('kernel') == 0x200000 and valid
        except RuntimeError:
            assert not valid

for broken in (False, True):
    connection, stream = MagicMock(), MagicMock()
    connection.__enter__.return_value = connection
    connection.makefile.return_value.__enter__.return_value = stream
    stream.readline.side_effect = [b'ERROR\n'] if broken else [f'OK {n}\n'.encode() for n in range(len(metrics.FIELDS))]
    with patch.object(metrics.socket, 'socket', return_value=connection), patch.object(metrics, 'qmp_commands') as qmp:
        try:
            assert metrics.snapshot('qmp', 'qtest', 0x200000) == dict(zip(metrics.FIELDS, range(len(metrics.FIELDS))))
            assert not broken
        except RuntimeError:
            assert broken
        assert [call.args[1] for call in qmp.call_args_list] == [[('stop', {})], [('cont', {})]]
        assert all(call.args[0].startswith(b'readq ') for call in stream.write.call_args_list)
print('PASS: storage observer layout refusal, read-only commands and VM resume')

# Bulk profile reads must preserve layout checking and resume-on-error too.
import struct
size = 64 + 32 * 9 * len(metrics.PROFILE_PHASES) * 192 + 32 * 9 * 4 * 160
for failure in ('none', 'invalid', 'layout', 'short'):
    data = bytearray(size)
    struct.pack_into('<8Q', data, 0, 0x545553544f523137, 1, 32, 9,
                     len(metrics.PROFILE_PHASES), 191 if failure == 'layout' else 192,
                     int(failure == 'invalid'), 160)
    struct.pack_into('<Q', data, 64, 7)
    connection, stream = MagicMock(), MagicMock()
    connection.__enter__.return_value = connection
    connection.makefile.return_value.__enter__.return_value = stream
    stream.readline.side_effect = [
        b'OK 0x' + data[off:off + (65535 if failure == 'short' else 65536)].hex().encode() + b'\n'
        for off in range(0, size, 65536)]
    symbol = f'ffffffff80200000 {size:x} D _ZN6kernel15storage_profile4dataE'
    with patch.object(metrics.subprocess, 'check_output', return_value=symbol), \
         patch.object(metrics.socket, 'socket', return_value=connection), \
         patch.object(metrics, 'qmp_commands') as qmp:
        try:
            result = metrics.profile_snapshot('qmp', 'qtest', 'kernel')
            assert failure == 'none' and result['rows'][0]['calls'] == 7
        except RuntimeError:
            assert failure != 'none'
        assert [call.args[1] for call in qmp.call_args_list] == [[('stop', {})], [('cont', {})]]
        assert all(call.args[0].startswith(b'read ') for call in stream.write.call_args_list)
print('PASS: storage profiling layout, invalid-sample/short-read refusal and VM resume')
