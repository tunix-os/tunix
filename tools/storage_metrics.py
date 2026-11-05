"""Read-only debug-fixture cache counters; not a production userspace ABI.

The supported x86 kernel links at physical address + 0xffffffff80000000.
Reject unknown symbol layouts. Stop vCPUs for each snapshot, outside fsbench's
measurement interval; never write guest RAM or reset the counters.
"""
import re
import socket
import subprocess
from iommu_test import qmp_commands

FIELDS = ('hits', 'misses', 'fills', 'fill_errors', 'writes', 'fences', 'reclaimed', 'pressure',
          'read_requests', 'write_requests', 'readahead_queued', 'readahead_completed',
          'writeback_batches', 'throttles')


def address(kernel):
    symbols = subprocess.run(['nm', '-S', str(kernel)], capture_output=True, text=True, check=True).stdout
    matches = [line.split() for line in symbols.splitlines()
               if re.search(r'cache.*8activityE$', line)]
    if len(matches) != 1 or len(matches[0]) != 4:
        raise RuntimeError('unknown cache counter symbol')
    symbol, size, _, _ = matches[0]
    physical = int(symbol, 16) - 0xffffffff80000000
    if int(size, 16) != len(FIELDS) * 8 or not 0x100000 <= physical < 0x10000000:
        raise RuntimeError('unsupported cache counter layout/address')
    return physical


def snapshot(qmp, qtest, physical):
    qmp_commands(qmp, [('stop', {})])
    try:
        values = {}
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.settimeout(3)
            sock.connect(str(qtest))
            with sock.makefile('rwb') as stream:
                for i, name in enumerate(FIELDS):
                    stream.write(f'readq {physical + 8*i:#x}\n'.encode())
                    stream.flush()
                    answer = stream.readline().decode().split()
                    if len(answer) != 2 or answer[0] != 'OK':
                        raise RuntimeError('cache counter snapshot failed')
                    values[name] = int(answer[1], 0)
        return values
    finally:
        qmp_commands(qmp, [('cont', {})])
