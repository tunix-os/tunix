# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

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
    if symbol:
        symbol += '\nffffffff80300000 B kernel_end'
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

# A version-two descriptor points at discovered-CPU heap arrays. Use a CPU
# index beyond both old 32- and 64-CPU boundaries and synthetic page tables.
import struct
cpus, banks, pagesize = 72, 9, 1 << 21
phases = len(metrics.PROFILE_PHASES)
row_size = cpus * banks * phases * 192
queue_size = cpus * banks * 4 * 160
root, pdpt, pd = 0x1000, 0x2000, 0x3000
rows, queues = 0x200000, 0xa00000
descriptor = 0x100000
for failure in ('none', 'invalid', 'layout', 'short', 'unmapped'):
    header = struct.pack('<11Q', 0x545553544f523137, 2, cpus, banks, phases,
                         191 if failure == 'layout' else 192, int(failure == 'invalid'),
                         160, root, rows, queues)
    row_data, queue_data = bytearray(row_size), bytearray(queue_size)
    struct.pack_into('<Q', row_data, (cpus - 1) * banks * phases * 192, 7)
    struct.pack_into('<Q', queue_data, (cpus - 1) * banks * 4 * 160, 4)
    pml4 = struct.pack('<Q', pdpt | 1).ljust(4096, b'\0')
    pointers = struct.pack('<Q', pd | 1).ljust(4096, b'\0')
    leaves = bytearray(4096)
    if failure != 'unmapped':
        for start, length in ((rows, row_size), (queues, queue_size)):
            for address in range(start, start + length, pagesize):
                struct.pack_into('<Q', leaves, address // pagesize * 8, address | 129)

    regions = {descriptor: header, root: pml4, pdpt: pointers, pd: leaves,
               rows: row_data, queues: queue_data}
    connection, stream = MagicMock(), MagicMock()
    connection.__enter__.return_value = connection
    connection.makefile.return_value.__enter__.return_value = stream
    def respond():
        _, addr, length = stream.write.call_args.args[0].split()
        addr, length = int(addr, 16), int(length, 16)
        for start, data in regions.items():
            if start <= addr and addr + length <= start + len(data):
                chunk = data[addr - start:addr - start + length]
                if failure == 'short':
                    chunk = chunk[:-1]
                return b'OK 0x' + chunk.hex().encode() + b'\n'
        return b'ERROR\n'
    stream.readline.side_effect = respond
    symbols = ('ffffffff80100000 0000000000000058 D _ZN6kernel15storage_profile4dataE\n'
               'ffffffff80200000 B kernel_end')
    with patch.object(metrics.subprocess, 'check_output', return_value=symbols), \
         patch.object(metrics.socket, 'socket', return_value=connection), \
         patch.object(metrics, 'qmp_commands') as qmp:
        try:
            result = metrics.profile_snapshot('qmp', 'qtest', 'kernel')
            assert failure == 'none' and result['version'] == 2
            assert result['rows'][0]['cpu'] == 71 and result['rows'][0]['calls'] == 7
            assert result['queues'][0]['cpu'] == 71 and result['queues'][0]['submissions'] == 4
        except RuntimeError:
            assert failure != 'none'
        assert [call.args[1] for call in qmp.call_args_list] == [[('stop', {})], [('cont', {})]]
        assert all(call.args[0].startswith(b'read ') for call in stream.write.call_args_list)
print('PASS: 72-CPU storage profiling, invalid-layout/page/read refusal and VM resume')
