#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Run the shared fsbench source in disposable Linux/FreeBSD VMs, never host mounts."""
from qemu_platform import GUEST_MEMORY_MIB, native_wait_profile, native_wait_args
from root_image import FILESYSTEM_FEATURES, copy_sparse
from storage_linux import initramfs
from storage_workload import check_report, verify_files, workload
import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import tempfile
import time
from smoke import LOCAL_QEMU
from qemu_affinity import Qmp, host_topology, validate_pins, pin_vcpus, pin_helpers, verify_affinity
from prepare_freebsd_tcp_peer import NAME, IMAGE_SHA256, digest

SOURCE = Path('userspace/tools/fsbench.cpp')


def run(args):
    if args.serial_io and (args.os != 'linux' or args.transport != 'ahci'):
        raise ValueError('--serial-io is a Linux AHCI comparison control')
    if args.volume_mib < 0:
        raise ValueError('--volume-mib cannot be negative')
    if args.large < 0:
        raise ValueError('--large cannot be negative')
    if args.format == 'ext4' and (args.os != 'linux' or args.filesystem != 'ext4'):
        raise ValueError('a journaled ext4 peer requires Linux and --filesystem ext4')
    if args.streams and (not 0 < args.streams <= args.large or args.large % args.streams
                         or args.profile_large):
        raise ValueError('streams require divisible total MiB without phase profiling')
    if args.data and args.format != 'ext4':
        raise ValueError('data mode applies to journaled ext4 only')
    if args.sync4k and not args.streams:
        raise ValueError('sync4k requires --streams')
    if args.mixed and (not args.large or args.streams or args.profile_large):
        raise ValueError('mixed requires a separate positive --large workload')
    commands = workload(args.large, args.profile_large, args.streams, mixed=args.mixed, sync4k=args.sync4k)
    size_mb = max(args.volume_mib, 256 if args.format == 'ext4' else 128,
                  args.large * 5 + 64 if args.mixed else args.large + max(128, args.large // 4))
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    pins, helpers = args.vcpu_pins, args.helper_cpus
    validate_pins(pins, helpers, host_topology())
    with tempfile.TemporaryDirectory(prefix='tunix-storage-peer-') as temporary:
        work = Path(temporary)
        disk = work / 'data.raw'
        with disk.open('wb') as f:
            f.truncate(size_mb << 20)
        subprocess.run(['mke2fs', '-q', '-F', '-t', args.format, '-b', '4096', '-O',
                        FILESYSTEM_FEATURES['ext4'] if args.format == 'ext4' else
                        'none,filetype,sparse_super,large_file', '-m', '0', str(disk)], check=True)
        trace_events = (['pci_nvme_io_cmd', 'pci_nvme_read', 'pci_nvme_write', 'pci_nvme_enqueue_req_completion'] if args.transport == 'nvme' else ['ide_bus_exec_cmd', 'execute_ncq_command_read', 'execute_ncq_command_write', 'ncq_finish'])
        events = work / 'trace-events'
        events.write_text('\n'.join(trace_events) + '\n')
        qmp, serial = work / 'qmp', output / f'{args.os}.serial'
        serial.unlink(missing_ok=True)
        command = ['taskset', '-c', ','.join(map(str, helpers)), str(LOCAL_QEMU),
                   '-machine', 'q35,kernel-irqchip=split', '-accel', 'kvm',
                   *native_wait_args('host,migratable=off', native_wait_profile()), '-smp', str(len(pins)), '-m', str(args.memory_mib), '-display', 'none',
                   *(['-mem-prealloc'] if args.preallocate_memory else []),
                   '-monitor', 'none', '-serial', f'file:{serial}', '-nic', 'none',
                   '-trace', f'events={events},file={output / (args.os + ".trace")}',
                   '-qmp', f'unix:{qmp},server=on,wait=off', '-S', '-no-reboot', '-no-shutdown',
                   '-device', 'amd-iommu,id=vi,dma-remap=on,intremap=on,xtsup=on,device-iotlb=off',
                   '-device', 'pcie-root-port,id=storageport,bus=pcie.0,addr=5,chassis=5',
                   '-drive', f'file={disk},format=raw,if=none,id=data,cache=writeback']
        if args.transport == 'nvme':
            command += ['-device', 'nvme,id=storage,bus=storageport,addr=0,serial=TUNIXPEER,max_ioqpairs=4,msix_qsize=5',
                        '-device', 'nvme-ns,drive=data,bus=storage,nsid=1,shared=off,logical_block_size=512,physical_block_size=4096']
        else:
            command += ['-device', 'ich9-ahci,id=storage,bus=storageport,addr=0',
                        '-device', 'ide-hd,drive=data,bus=storage.0,logical_block_size=512,physical_block_size=4096']
        metadata = {'os': args.os, 'transport': args.transport, 'fsbench_sha256': hashlib.sha256(SOURCE.read_bytes()).hexdigest(),
                    'preallocate_memory': args.preallocate_memory,
                    'commands': commands, 'disk_mib': size_mb, 'serial_io': args.serial_io, 'trace_events': trace_events, 'memory': f'{args.memory_mib}M', 'vcpu_count': len(pins), 'data': args.data,
                    'format': ('ext4 4096-byte blocks, ' + FILESYSTEM_FEATURES['ext4'] if args.format == 'ext4'
                               else 'ext2 4096-byte blocks, filetype/sparse_super/large_file; no journal')}
        if args.os == 'linux':
            kernel = args.kernel.resolve()
            benchmark = work / 'fsbench'
            subprocess.run(['g++', '-static', '-std=c++20', '-O2', '-DFSBENCH_STANDALONE',
                            str(SOURCE), '-o', str(benchmark)], check=True)
            device = 'nvme0n1' if args.transport == 'nvme' else 'sda'
            options = f'-o data={args.data} ' if args.data else ''
            script = f'mount {options}-t {args.filesystem} /dev/{device} /mnt\ncat /proc/mounts\n'
            if args.serial_io:
                script += 'echo 64 > /sys/block/sda/queue/max_sectors_kb\necho 64 > /sys/block/sda/queue/read_ahead_kb\n'
            script += f'echo QUEUE_DEPTH\ncat /sys/block/{device}/device/queue_depth || true\necho MAX_SECTORS_KB\ncat /sys/block/{device}/queue/max_sectors_kb\necho READ_AHEAD_KB\ncat /sys/block/{device}/queue/read_ahead_kb\ncat /proc/diskstats\necho STORAGE_PEER_BEGIN\n'
            script += commands + '\ncat /proc/diskstats\numount /mnt\necho STORAGE_PEER_PASS\npoweroff -f\n'
            archive = initramfs(work, kernel, script, [benchmark], args.builtin_kernel)
            command += ['-kernel', str(kernel), '-initrd', str(archive), '-append',
                        'console=ttyS0 rdinit=/init panic=-1 amd_iommu=on iommu.strict=1' + (' libata.force=noncq' if args.serial_io else '')]
            metadata['kernel'] = str(kernel)
            metadata['kernel_sha256'] = digest(kernel)
            metadata['driver'] = args.filesystem if args.builtin_kernel or args.format == 'ext4' else 'ext4 compatibility driver for ext2 (host kernel configuration)'
            metadata['builtin_kernel'] = args.builtin_kernel
        else:
            image = (args.freebsd / NAME.removesuffix('.xz')).resolve()
            if digest(image) != IMAGE_SHA256:
                raise RuntimeError('FreeBSD image checksum mismatch')
            seed = work / 'seed'
            seed.mkdir()
            (seed / 'meta-data').write_text('instance-id: tunix-storage-v14\nlocal-hostname: storage-peer\n')
            script = '#!/bin/sh\nset -eu\nuname -a\nc++ -O2 -std=c++20 -DFSBENCH_STANDALONE /tmp/fsbench.cpp -o /fsbench\n'
            device = 'nda0' if args.transport == 'nvme' else 'ada0'
            script += f'kldload ext2fs\nmount -t ext2fs /dev/{device} /mnt\nmount\niostat -x\necho STORAGE_PEER_BEGIN\n'
            script += commands + '\numount /mnt\necho STORAGE_PEER_PASS\nshutdown -p now\n'
            config = {'write_files': [{'path': '/tmp/fsbench.cpp', 'content': SOURCE.read_text()},
                                      {'path': '/tmp/storage.sh', 'content': script}],
                      'runcmd': ['sh /tmp/storage.sh > /dev/ttyu0 2>&1']}
            (seed / 'user-data').write_text('#cloud-config\n' + json.dumps(config))
            iso = work / 'seed.iso'
            subprocess.run(['xorriso', '-as', 'mkisofs', '-quiet', '-V', 'cidata', '-o',
                            str(iso), str(seed)], check=True, capture_output=True)
            command += ['-drive', f'file={image},format=qcow2,if=none,id=bootdisk,snapshot=on',
                        '-device', 'virtio-blk-pci,drive=bootdisk,bootindex=1', '-cdrom', str(iso)]
            metadata.update(kernel='FreeBSD 15.0-RELEASE', driver='ext2fs', image_sha256=IMAGE_SHA256)
        (output / f'{args.os}.command.json').write_text(json.dumps(command, indent=2))
        (output / f'{args.os}.metadata.json').write_text(json.dumps(metadata, indent=2))
        with (output / f'{args.os}.stderr').open('w') as errors:
            process = subprocess.Popen(command, stdout=errors, stderr=errors)
            try:
                monitor = Qmp(qmp, process)
                affinity = pin_vcpus(monitor, process, pins, helpers)
                pin_helpers(process, affinity)
                monitor.command('cont')
                monitor.close()
                began = False
                deadline = time.monotonic() + (600 if args.large else 240)
                while time.monotonic() < deadline:
                    text = serial.read_text(errors='replace') if serial.exists() else ''
                    if not began and 'STORAGE_PEER_BEGIN' in text:
                        pin_helpers(process, affinity)
                        affinity['measurement_start'] = verify_affinity(process, affinity)
                        began = True
                    if 'STORAGE_PEER_PASS' in text:
                        affinity['measurement_end'] = verify_affinity(process, affinity)
                        check_report(text, args.large, args.streams, args.mixed, args.sync4k)
                        break
                    if process.poll() is not None:
                        raise RuntimeError('Peer exited before completion')
                    time.sleep(.05)
                else:
                    raise RuntimeError(f'{args.os} storage peer timeout; see {serial}')
                (output / f'{args.os}.affinity.json').write_text(json.dumps(affinity, indent=2))
            finally:
                process.kill()
                process.wait(timeout=10)
        with (output / f'{args.os}.fsck.txt').open('w') as f:
            subprocess.run(['e2fsck', '-fn', str(disk)], stdout=f, stderr=subprocess.STDOUT, check=True)
        verify_files(disk, '', args.large, args.profile_large, args.streams, args.mixed)
        # Preserve the disposable filesystem for exact independent byte checks.
        with tempfile.TemporaryDirectory(dir=output) as staging:
            saved = Path(staging) / 'peer.raw'
            with disk.open('rb') as src, saved.open('xb') as dst:
                copy_sparse(src, dst, 0, 0)
            saved.replace(output / f'{args.os}.{args.format}.raw')
        print(f'PASS: {args.os} matched source/workload, affinity and clean {args.format}')

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--os', choices=('linux', 'freebsd'), required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--transport', choices=('ahci', 'nvme'), default='ahci')
    parser.add_argument('--format', choices=('ext2', 'ext4'), default='ext2', help='on-disk format')
    parser.add_argument('--filesystem', choices=('ext2', 'ext4'), default='ext2')
    parser.add_argument('--builtin-kernel', action='store_true', help='All guest drivers built in; no host modules')
    parser.add_argument('--serial-io', action='store_true', help='Linux: no NCQ, 64-KiB request/readahead ceiling')
    parser.add_argument('--profile-large', action='store_true')
    parser.add_argument('--memory-mib', type=int, default=GUEST_MEMORY_MIB,
                        choices=range(128, 65537), metavar='MiB')
    parser.add_argument('--preallocate-memory', action='store_true',
                        help='Populate guest RAM before measurement to separate host demand faults')
    parser.add_argument('--volume-mib', type=int, default=0, metavar='MiB',
                        help='Minimum disposable fsbench filesystem size, independent of workload')
    parser.add_argument('--streams', type=int, default=0)
    parser.add_argument('--sync4k', action='store_true')
    parser.add_argument('--mixed', action='store_true')
    parser.add_argument('--data', choices=('ordered', 'writeback', 'journal'))
    def cpus(s):
        return [int(cpu) for cpu in s.split(',')]
    parser.add_argument('--vcpu-pins', type=cpus, default=[1, 2])
    parser.add_argument('--helper-cpus', type=cpus, default=[0, 8, 16, 24])
    parser.add_argument('--large', type=int, default=0, help='Additional MiB file and same-sized remove case')
    parser.add_argument('--kernel', type=Path, default=Path('/boot/vmlinuz-' + os.uname().release))
    parser.add_argument('--freebsd', type=Path, default=Path('build/network-peers'))
    run(parser.parse_args())
