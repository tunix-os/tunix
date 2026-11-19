#!/usr/bin/env python3
"""Run the shared fsbench source in disposable Linux/FreeBSD VMs, never host mounts."""
from qemu_platform import GUEST_MEMORY_MIB
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time
from smoke import LOCAL_QEMU
from qemu_affinity import Qmp, host_topology, validate_pins, pin_vcpus, pin_helpers, verify_affinity
from prepare_freebsd_tcp_peer import NAME, IMAGE_SHA256, digest
from httpget_fixture import verify_storage_pattern

SOURCE = Path('userspace/tools/fsbench.cpp')
COMMANDS = '''
/fsbench /mnt/bench 8
/fsbench /mnt/bench2 8
for n in 1 2 3; do
    /fsbench /mnt/bench 8 read & a=$!
    /fsbench /mnt/bench2 8 read & b=$!
    wait "$a"
    wait "$b"
done
/fsbench /mnt/overwrite 2 overwrite
/fsbench /mnt/parallel1 2 & a=$!
/fsbench /mnt/parallel2 2 & b=$!
wait "$a"
wait "$b"
/fsbench /mnt/reclaim 8 remove
/fsbench /mnt/orphan 8 orphan
/fsbench /mnt/truncated 8 truncate
sync
'''


def run(args):
    if args.serial_io and (args.os != 'linux' or args.transport != 'ahci'):
        raise ValueError('--serial-io is a Linux AHCI comparison control')
    if not 0 <= args.large <= 4096:
        raise ValueError('--large must be 0..4096 MiB')
    commands = COMMANDS.replace('/mnt/reclaim 8 remove', f'/mnt/reclaim {args.large or 8} remove')
    if args.large:
        commands = commands.replace('sync\n', f'/fsbench /mnt/large {args.large}' + (' profile' if args.profile_large else '') + '\nsync\n')
    size_mb = max(128, args.large + max(128, args.large // 4))
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    pins, helpers = [1, 2], [0, 8, 16, 24]
    validate_pins(pins, helpers, host_topology())
    with tempfile.TemporaryDirectory(prefix='tunix-storage-peer-') as temporary:
        work = Path(temporary)
        disk = work / 'data.raw'
        with disk.open('wb') as f:
            f.truncate(size_mb << 20)
        subprocess.run(['mke2fs', '-q', '-F', '-t', 'ext2', '-b', '4096', '-O',
                        'none,filetype,sparse_super,large_file', str(disk)], check=True)
        trace_events = (['pci_nvme_io_cmd', 'pci_nvme_read', 'pci_nvme_write', 'pci_nvme_enqueue_req_completion'] if args.transport == 'nvme' else ['ide_bus_exec_cmd', 'execute_ncq_command_read', 'execute_ncq_command_write', 'ncq_finish'])
        events = work / 'trace-events'
        events.write_text('\n'.join(trace_events) + '\n')
        qmp, serial = work / 'qmp', output / f'{args.os}.serial'
        serial.unlink(missing_ok=True)
        command = ['taskset', '-c', ','.join(map(str, helpers)), str(LOCAL_QEMU),
                   '-machine', 'q35,kernel-irqchip=split', '-accel', 'kvm', '-cpu',
                   'host,migratable=off', '-smp', '2', '-m', str(GUEST_MEMORY_MIB), '-display', 'none',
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
                    'commands': commands, 'disk_mib': size_mb, 'serial_io': args.serial_io, 'trace_events': trace_events, 'memory': '1G', 'vcpu_count': 2,
                    'format': 'ext2 4096-byte blocks, filetype/sparse_super/large_file; no journal'}
        if args.os == 'linux':
            kernel = args.kernel.resolve()
            version = kernel.name.removeprefix('vmlinuz-')
            root = work / 'initroot'
            for directory in ('bin', 'dev', 'proc', 'sys', 'mnt', 'modules', 'tmp'):
                (root / directory).mkdir(parents=True)
            shutil.copy2('/bin/busybox', root / 'bin/busybox')
            (root / 'bin/sh').symlink_to('busybox')
            subprocess.run(['g++', '-static', '-std=c++20', '-O2', '-DFSBENCH_STANDALONE',
                            str(SOURCE), '-o', str(root / 'fsbench')], check=True)
            modules = []
            for driver in (() if args.builtin_kernel else ('8250', 'ahci', 'sd_mod', 'nvme')):
                lines = subprocess.check_output(['modprobe', '--set-version', version,
                                                  '--show-depends', driver], text=True)
                for line in lines.splitlines():
                    if not line.startswith('insmod '):
                        continue
                    source = Path(line.split()[1])
                    target = root / 'modules' / source.name.removesuffix('.zst')
                    if target.name in modules:
                        continue
                    with target.open('wb') as f:
                        subprocess.run(['zstd', '-dc', str(source)], stdout=f, check=True)
                    modules.append(target.name)
            script = '#!/bin/sh\nset -eu\nexport PATH=/bin\n/bin/busybox --install -s /bin\n'
            script += 'mount -t proc proc /proc\nmount -t sysfs sys /sys\nmount -t devtmpfs dev /dev\n'
            script += ''.join(f'insmod /modules/{name}\n' for name in modules)
            device = 'nvme0n1' if args.transport == 'nvme' else 'sda'
            script += f'exec > /dev/ttyS0 2>&1\nsleep 2\nuname -a\nmount -t {args.filesystem} /dev/{device} /mnt\ncat /proc/mounts\n'
            if args.serial_io:
                script += 'echo 64 > /sys/block/sda/queue/max_sectors_kb\necho 64 > /sys/block/sda/queue/read_ahead_kb\n'
            script += f'echo QUEUE_DEPTH\ncat /sys/block/{device}/device/queue_depth || true\necho MAX_SECTORS_KB\ncat /sys/block/{device}/queue/max_sectors_kb\necho READ_AHEAD_KB\ncat /sys/block/{device}/queue/read_ahead_kb\ncat /proc/diskstats\necho STORAGE_PEER_BEGIN\n'
            script += commands + '\ncat /proc/diskstats\numount /mnt\necho STORAGE_PEER_PASS\npoweroff -f\n'
            (root / 'init').write_text(script)
            (root / 'init').chmod(0o755)
            archive = work / 'init.cpio'
            names = '\n'.join(['.'] + [str(p.relative_to(root)) for p in root.rglob('*')]) + '\n'
            with archive.open('wb') as f:
                subprocess.run(['cpio', '-o', '-H', 'newc'], cwd=root, input=names.encode(), stdout=f, check=True)
            command += ['-kernel', str(kernel), '-initrd', str(archive), '-append',
                        'console=ttyS0 rdinit=/init panic=-1 amd_iommu=on iommu.strict=1' + (' libata.force=noncq' if args.serial_io else '')]
            metadata['kernel'] = str(kernel)
            metadata['kernel_sha256'] = digest(kernel)
            metadata['driver'] = args.filesystem if args.builtin_kernel else 'ext4 compatibility driver for ext2 (host kernel configuration)'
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
                        if text.count('fsbench: verified') != 14 + bool(args.large):
                            raise RuntimeError('Incomplete storage workload')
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
        files = [('bench', 8, False), ('bench2', 8, False), ('overwrite', 2, True),
                 ('parallel1', 2, False), ('parallel2', 2, False), ('truncated', 0, False)]
        if args.large:
            files.append(('large', args.large, args.profile_large))
        for name, size, alternate in files:
            extracted = work / (name + '.bytes')
            subprocess.run(['debugfs', '-R', f'dump /{name} {extracted}', str(disk)],
                           check=True, capture_output=True)
            data = extracted.read_bytes()
            if len(data) != size << 20 or not verify_storage_pattern(data, alternate):
                raise RuntimeError(f'{name}: persisted bytes differ')
        # Preserve the disposable filesystem for exact independent byte checks.
        shutil.copyfile(disk, output / f'{args.os}.ext2.raw')
        print(f'PASS: {args.os} matched source/workload, affinity and clean ext2')

if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--os', choices=('linux', 'freebsd'), required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--transport', choices=('ahci', 'nvme'), default='ahci')
    parser.add_argument('--filesystem', choices=('ext2', 'ext4'), default='ext2')
    parser.add_argument('--builtin-kernel', action='store_true', help='All guest drivers built in; no host modules')
    parser.add_argument('--serial-io', action='store_true', help='Linux: no NCQ, 64-KiB request/readahead ceiling')
    parser.add_argument('--profile-large', action='store_true')
    parser.add_argument('--large', type=int, default=0, help='Additional MiB file and same-sized remove case')
    parser.add_argument('--kernel', type=Path, default=Path('/boot/vmlinuz-' + os.uname().release))
    parser.add_argument('--freebsd', type=Path, default=Path('build/network-peers'))
    run(parser.parse_args())
