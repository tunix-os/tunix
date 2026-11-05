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
