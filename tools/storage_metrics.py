# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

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
               if re.search(r'cache.*8activityE(?:\.lto_priv\.\d+)?$', line)]
    if len(matches) != 1 or len(matches[0]) != 4:
        raise RuntimeError('unknown cache counter symbol')
    symbol, size, _, _ = matches[0]
    physical = int(symbol, 16) - 0xffffffff80000000
    end = next((int(line.split()[0], 16) - 0xffffffff80000000
                for line in symbols.splitlines() if line.split()[-1:] == ['kernel_end']), 0)
    if int(size, 16) != len(FIELDS) * 8 or not 0x100000 <= physical <= end - int(size, 16):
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

# Versioned private profiling layout. All CPUs are stopped during bulk reads.
PROFILE_PHASES = ('user_copy ext2_write ext2_prepare ext2_mutate ext2_promote ext2_read '
                  'file_fill file_copy file_promote cache_acquire cache_store cache_flush '
                  'cache_read block_read block_write nvme_submit nvme_copy nvme_complete '
                  'nvme_publish nvme_lock nvme_queue nvme_hardware ahci_copy page_alloc '
                  'file_retire ext2_group ext2_publication ext2_sync ahci_worker '
                  'page_free vm_shootdown ext2_scratch ext2_scratch_free ext2_map ext2_validate '
                  'ext2_stage ext2_commit file_reserve file_retire_page ext2_file_prepare '
                  'file_read_prepare file_write_prepare file_write_complete '
                  'jbd2_full jbd2_fast jbd2_checkpoint jbd2_fence '
                  'file_lifecycle file_domain_wait file_prefill file_submit '
                  'file_read_fault file_write_fault user_direct '
                  'vfs_open vfs_close vfs_rename vfs_unlink ext2_lookup ext2_create '
                  'ext2_rename ext2_unlink ext2_ialloc ext2_insert ext2_store ext2_drop ext2_probe').split()
PROFILE_FIELDS = ('calls bytes wall_ns cpu_ns exclusive_wall_ns exclusive_cpu_ns '
                  'maximum_wall_ns maximum_cpu_ns').split()


def profile_snapshot(qmp, qtest, kernel):
    import struct
    symbols = subprocess.check_output(['nm', '-S', str(kernel)], text=True)
    matches = [line.split() for line in symbols.splitlines()
               if line.endswith('_ZN6kernel15storage_profile4dataE')]
    if len(matches) != 1:
        raise RuntimeError('missing storage profiler layout')
    symbol, size, _, _ = matches[0]
    base, size = int(symbol, 16) - 0xffffffff80000000, int(size, 16)
    image_end = next((int(row.split()[0], 16) - 0xffffffff80000000
                      for row in symbols.splitlines() if row.split()[-1:] == ['kernel_end']), 0)
    if base < 0x100000 or size < 64 or base + size > image_end:
        raise RuntimeError('invalid storage profiler extent')
    qmp_commands(qmp, [('stop', {})])
    try:
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.settimeout(10)
            sock.connect(str(qtest))
            with sock.makefile('rwb') as stream:
                def physical(address, amount):
                    stream.write(f'read {address:#x} {amount:#x}\n'.encode())
                    stream.flush()
                    answer = stream.readline().decode().split()
                    if len(answer) != 2 or answer[0] != 'OK':
                        raise RuntimeError('storage profiler snapshot failed')
                    chunk = bytes.fromhex(answer[1].removeprefix('0x'))
                    if len(chunk) != amount:
                        raise RuntimeError('short storage profiler read')
                    return chunk

                if size != 88:
                    raise RuntimeError('unsupported storage profiler descriptor size')
                header = physical(base, size)
                magic, version, cpus, banks, phases, row_bytes, invalid, queue_bytes, root, rows, queues = struct.unpack('<11Q', header)
                if ((magic, version, banks, phases, row_bytes, queue_bytes) !=
                        (0x545553544f523137, 2, 9, len(PROFILE_PHASES), 192, 160)):
                    raise RuntimeError('unsupported storage profiler layout')
                if not cpus and not any((root, rows, queues, invalid)):
                    return {'version': version, 'invalid': 0, 'rows': [], 'queues': []}
                if not cpus or not root or not rows or not queues:
                    raise RuntimeError('incomplete storage profiler descriptor')

                # Heap extents can span discontiguous frames. Walk the kernel
                # root explicitly: a stopped vCPU may have the KPTI user CR3.
                tables = {}
                def virtual(address, length):
                    result = bytearray()
                    while length:
                        table = root
                        for shift in (39, 30, 21, 12):
                            if table not in tables:
                                tables[table] = physical(table, 4096)
                            slot = ((address >> shift) & 511) * 8
                            entry, = struct.unpack_from('<Q', tables[table], slot)
                            if not entry & 1:
                                raise RuntimeError('unmapped storage profiler page')
                            table = entry & 0x000ffffffffff000
                            if shift == 12 or (shift in (21, 30) and entry & 128):
                                mask = (1 << shift) - 1
                                offset = address & mask
                                amount = min(length, mask + 1 - offset, 65536)
                                result.extend(physical((table & ~mask) + offset, amount))
                                length -= amount
                                address += amount
                                break
                    return result

                data = virtual(rows, cpus * banks * phases * row_bytes)
                data.extend(virtual(queues, cpus * banks * 4 * queue_bytes))
        if invalid:
            raise RuntimeError(f'invalid storage profiler samples: {invalid}')
        result = {'version': version, 'invalid': invalid, 'rows': [], 'queues': []}
        offset = 0
        for cpu in range(cpus):
            for bank in range(banks):
                for phase in PROFILE_PHASES:
                    values = struct.unpack_from('<24Q', data, offset)
                    offset += row_bytes
                    if values[0]:
                        result['rows'].append(dict(cpu=cpu, bank=bank, phase=phase,
                            **dict(zip(PROFILE_FIELDS, values[:8])), histogram=list(values[8:])))
        for cpu in range(cpus):
            for bank in range(banks):
                for queue in range(4):
                    values = struct.unpack_from('<20Q', data, offset)
                    offset += queue_bytes
                    if values[0]:
                        result['queues'].append(dict(cpu=cpu, bank=bank, queue=queue,
                            submissions=values[0], bytes=values[1], depth_sum=values[2],
                            depth_peak=values[3], depth_histogram=list(values[4:])))
        if offset != len(data):
            raise RuntimeError('storage profiler trailing layout mismatch')
        return result
    finally:
        qmp_commands(qmp, [('cont', {})])
