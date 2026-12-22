#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Bounded NVMe VM fixture; uses disposable regular files, never host disks."""
from qemu_platform import GUEST_MEMORY_MIB, native_wait_args, native_wait_profile
import argparse
import hashlib
import json
import socket
from pathlib import Path
import subprocess
import tempfile
import time

from smoke import LOCAL_QEMU, SGR
from iommu_test import qmp_commands
import pci_group_fixture
import uefi


def readback(qmp, qtest):
    """Independent host observation after stopping vCPUs; never changes DMA state."""
    buses = qmp_commands(qmp, [('query-pci', {})])[0]
    found = []
    def visit(devices):
        for device in devices:
            if device.get('qdev_id') in ('storage', 'storage1'):
                found.append(device)
            visit(device.get('pci_bridge', {}).get('devices', []))
    for bus in buses:
        visit(bus['devices'])
    if not found:
        raise RuntimeError('no NVMe controller in QMP inventory')
    observations = []
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(3)
        sock.connect(str(qtest))
        with sock.makefile('rwb') as stream:
            def command(text):
                stream.write((text + '\n').encode())
                stream.flush()
                words = stream.readline().decode().split()
                if not words or words[0] != 'OK':
                    raise RuntimeError('NVMe qtest readback failed')
                return int(words[1], 0) if len(words) == 2 else None
            original = command('inl 0xcf8')
            try:
                for device in found:
                    selector = 0x80000004 | (device['bus'] << 16) | (device['slot'] << 11) | (device['function'] << 8)
                    command(f'outl 0xcf8 {selector}')
                    pci_command = command('inw 0xcfc')
                    base = next(r['address'] for r in device['regions'] if r['bar'] == 0)
                    observations.append({'id': device['qdev_id'], 'pci_command': pci_command,
                                         'cc': command(f'readl {base + 0x14}'),
                                         'csts': command(f'readl {base + 0x1c}')})
            finally:
                command(f'outl 0xcf8 {original}')
    return observations


def run(args):
    args.output.mkdir(parents=True, exist_ok=True)
    label = ('uefi' if args.uefi else 'bios') + '-' + args.vendor + '-' + args.profile + ('-multi' if args.controllers == 2 else '') + f'-cpu{args.cpus}-q{args.queues}' + (f'-aw{args.intel_aw_bits}' if args.vendor == 'intel' and args.intel_aw_bits != 39 else '')
    if args.mdts != 7:
        label += f'-mdts{args.mdts}'
    if args.namespaces != 2:
        label += f'-ns{args.namespaces}'
    serial = (args.output / (label + '.serial')).resolve()
    serial.unlink(missing_ok=True)
    with tempfile.TemporaryDirectory(prefix='tunix-nvme-') as temporary:
        work = Path(temporary)
        disks = []
        originals = []
        for n in range(args.namespaces):
            content = bytearray(16 * 1024 * 1024)
            content[:65536] = bytes((i * 17 + n * 31) & 255 for i in range(65536))
            if args.profile == 'filesystems-read':
                import fat32_fixture, ext2_fixture
                source = work / f'fs{n}'
                if n == 0:
                    content = bytearray(fat32_fixture.disk(source))
                else:
                    features = 'fast_commit' if n == 2 else None
                    content = bytearray(ext2_fixture.disk(source, ext4_features=features))
            disk = work / f'data{n}.raw'
            disk.write_bytes(content)
            disks.append(disk)
            originals.append(content)
        qmp, qtest = work / 'qmp', work / 'qtest'
        command = [str(LOCAL_QEMU), '-machine', 'q35,kernel-irqchip=split',
                   '-accel', 'kvm', *native_wait_args('host,migratable=off', native_wait_profile()),
                   '-smp', str(args.cpus), '-m', str(GUEST_MEMORY_MIB),
                   '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0,snapshot=on',
                   '-boot', 'c', '-display', 'none', '-monitor', 'none', '-serial', f'file:{serial}',
                   '-qmp', f'unix:{qmp},server=on,wait=off',
                   '-qtest', f'unix:{qtest},server=on,wait=off', '-qtest-log', '/dev/null', '-S',
                   '-nic', 'none', '-no-reboot', '-no-shutdown',
                   '-device', 'pcie-root-port,id=storageport,bus=pcie.0,addr=5,chassis=5',
                   '-device', f'nvme,id=storage,bus=storageport,addr=0,serial=TUNIXTEST,mdts={args.mdts},max_ioqpairs={args.queues},msix_qsize={args.queues + 1}',
                   '-fw_cfg', 'name=opt/tunix/iommu,string=q35-isolated-v1',
                   '-device', (f'intel-iommu,id=vi,intremap=on,aw-bits={args.intel_aw_bits}' if args.vendor == 'intel' else
                               'amd-iommu,id=vi,dma-remap=on,intremap=on,xtsup=on,device-iotlb=off'),
                   *uefi.flags(args, work)]
        if args.controllers == 2:
            command += ['-device', 'pcie-root-port,id=storageport1,bus=pcie.0,addr=6,chassis=6',
                        '-device', f'nvme,id=storage1,bus=storageport1,addr=0,serial=TUNIXTEST1,mdts={args.mdts},max_ioqpairs={args.queues},msix_qsize={args.queues + 1}']
        if args.profile in ('io-error', 'timeout', 'dma-fault', 'command-fault', 'flush-error', 'bad-completion', 'overflow'):
            command += ['-fw_cfg', f'name=opt/tunix/nvme-test,string={args.profile}']
        if args.profile == 'normal':
            # Place an unassignable namespace first in the controller's active list.
            # The ordinary read/write checks below must still reach its supported peers.
            command += ['-blockdev', 'driver=null-co,node-name=shared,size=16777216',
                        '-device', 'nvme-ns,bus=storage,shared=on,drive=shared,nsid=1']
        for n, disk in enumerate(disks):
            size = 512 if n == 0 or args.profile == 'filesystems-read' else 4096
            if n == 0 and args.profile in ('io-error', 'timeout', 'flush-error', 'overflow'):
                command += ['-blockdev', json.dumps({'driver': 'file', 'node-name': 'file0', 'filename': str(disk)}),
                            '-blockdev', json.dumps({'driver': 'blkdebug', 'node-name': 'debug0', 'image': 'file0',
                                'inject-error': [{'event': 'flush_to_disk' if args.profile == 'flush-error' else 'write_aio',
                                                  'errno': 5, 'once': True,
                                                  'delay-ns': 6000000000 if args.profile in ('timeout', 'overflow') else 0}]}),
                            '-blockdev', json.dumps({'driver': 'raw', 'node-name': 'data0', 'file': 'debug0'})]
            else:
                command += ['-drive', f'file={disk},format=raw,if=none,id=data{n},cache=writeback' + (',readonly=on' if args.profile == 'filesystems-read' else '')]
            bus = 'storage1' if args.controllers == 2 and n else 'storage'
            shared = 'on' if args.profile == 'shared-namespace' else 'off'
            command += ['-device', f'nvme-ns,bus={bus},shared={shared},drive=data{n},nsid={3 + n * 6},logical_block_size={size},physical_block_size={size}']
        (args.output / (label + '.command.json')).write_text(json.dumps(command, indent=2))
        with (args.output / (label + '.stderr')).open('w') as error:
            process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=error, stderr=error)
            try:
                evidence = pci_group_fixture.configure(qtest, args.profile != 'group-denied', ports=(5, 6) if args.controllers == 2 else (5,))
                (args.output / (label + '.acs.json')).write_text(json.dumps(evidence, indent=2))
                qmp_commands(qmp, [('cont', {})])
                deadline = time.monotonic() + 120
                injected = False
                while time.monotonic() < deadline:
                    text = SGR.sub(b'', serial.read_bytes()).decode(errors='replace') if serial.exists() else ''
                    if args.profile == 'overflow' and not injected and 'nvme-test: overflow injection ready' in text:
                        # Inject live: QMP stop drains block I/O and would wait
                        # for the intentionally delayed request to finish.
                        value = {'path': '/machine/peripheral/vi', 'property': 'tunix-fault-overflow'}
                        result = qmp_commands(qmp, [('qom-set', {**value, 'value': True}), ('qom-get', value)])
                        if result[1] is not True:
                            raise RuntimeError('overflow injection readback failed')
                        (args.output / (label + '.injection.json')).write_text(json.dumps({**value, 'readback': result[1]}))
                        injected = True
                    refusal = args.profile in ('group-denied', 'shared-namespace')
                    if refusal and 'startup refused controller=' in text and '[panic]' in text:
                        break
                    if '[panic]' in text or 'FAILED' in text:
                        raise RuntimeError('NVMe guest failed; see ' + str(serial))
                    mode = {'io-error': 1, 'timeout': 2, 'dma-fault': 3, 'command-fault': 4, 'flush-error': 5, 'bad-completion': 6, 'overflow': 7}.get(args.profile)
                    marker = (f'nvme-test: failure mode={mode} contained BME=0; backing retained' if mode else
                              'nvme-test: read/write, snapshot, cross-queue flush and activity waits passed')
                    if args.profile == 'filesystems-read':
                        modern = int(args.namespaces == 3)
                        marker = (f'nvme-read: complete disks={args.namespaces} FAT32=1 '
                                  f'ext2=1 ext4={modern} interrupts=')
                    if not refusal and marker in text:
                        break
                    if process.poll() is not None:
                        raise RuntimeError('QEMU exited; see stderr')
                    time.sleep(.05)
                else:
                    raise RuntimeError('NVMe timeout; see ' + str(serial))
                if args.profile == 'normal' and (
                    'namespace=1 refused' not in text or
                    'nvme-test: queue wrapping, retained completions and reserved writeback passed' not in text or
                    'nvme-test: remapped completion interrupts=' not in text or
                    'nvme-test: concurrent producers and independent namespace queues passed' not in text or
                    'nvme-test: queue-owner IRQ CPUs observed=' not in text):
                    raise RuntimeError('missing queue pressure, concurrent producer or actual IRQ evidence')
                if args.profile == 'normal' and not any(
                    line.endswith(f'queues={min(args.cpus, args.queues)}') for line in text.splitlines()
                ):
                    raise RuntimeError('guest did not negotiate the expected number of I/O queues')
                if args.vendor == 'intel' and not refusal:
                    width = args.intel_aw_bits
                    walk = f'iommu: VT-d second-stage address width={width} levels={4 if width == 48 else 3}'
                    if walk not in text:
                        raise RuntimeError('missing selected VT-d walk evidence')
                # Stopping may drain the six-second fault-injection request.
                qmp_commands(qmp, [('stop', {})], timeout=10)
                hardware = readback(qmp, qtest)
                if len(hardware) != args.controllers or any(
                    bool(c['pci_command'] & 4) != (args.profile in ('normal', 'filesystems-read')) for c in hardware):
                    raise RuntimeError('incorrect independent NVMe bus-master readback')
                (args.output / (label + '.hardware.json')).write_text(json.dumps(hardware, indent=2))
                process.kill()  # Verify persistence without QEMU's graceful-close flush.
                process.wait(timeout=10)
                for n, disk in enumerate(disks):
                    expected = originals[n]
                    if args.profile == 'normal' or (args.profile == 'flush-error' and n == 0):
                        expected[65536:131072] = bytes((0xa5 ^ i ^ n) & 255 for i in range(65536))
                    if args.profile == 'normal':
                        large = 4096 << args.mdts
                        expected[1048576:1048576 + large] = bytes((0x3c ^ i ^ n) & 255 for i in range(large))
                    actual = disk.read_bytes()
                    # Faulted DMA may partially write the intended request extent;
                    # it must never alter bytes outside that uncertain operation.
                    if args.profile in ('dma-fault', 'bad-completion') and n == 0:
                        actual = actual[:65536] + expected[65536:131072] + actual[131072:]
                    if actual != expected:
                        raise RuntimeError('disk contents mismatch or unrelated extent changed')
                (args.output / (label + '.evidence.json')).write_text(json.dumps({
                    'boot_sha256': hashlib.sha256(args.disk.read_bytes()).hexdigest(),
                    'disk_sha256': [hashlib.sha256(d.read_bytes()).hexdigest() for d in disks],
                    'logical_sector_sizes': [512 if n == 0 or args.profile == 'filesystems-read' else 4096 for n in range(len(disks))], 'namespace_ids': [3 + 6*n for n in range(len(disks))], 'profile': args.profile,
                }, indent=2))
                print('PASS: NVMe ' + label + ' host-verified disk effects')
            finally:
                if process.poll() is None:
                    process.kill()
                    process.wait(timeout=10)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--vendor', choices=('amd', 'intel'), default='amd')
    parser.add_argument('--intel-aw-bits', type=int, choices=(39, 48), default=39)
    parser.add_argument('--profile', choices=('normal', 'filesystems-read', 'io-error', 'timeout', 'dma-fault', 'command-fault', 'flush-error', 'bad-completion', 'overflow', 'group-denied', 'shared-namespace'), default='normal')
    parser.add_argument('--controllers', type=int, choices=(1, 2), default=1)
    parser.add_argument('--cpus', type=int, default=2)
    parser.add_argument('--namespaces', type=int, default=2)
    parser.add_argument('--mdts', type=int, choices=range(4, 10), default=7)
    parser.add_argument('--queues', type=int, default=4)
    uefi.arguments(parser)
    args = parser.parse_args()
    if args.cpus < 2 or not 1 <= args.queues <= 2047:
        parser.error("expected at least two CPUs and enough MSI-X entries for I/O plus admin")
    probe = args.profile == 'filesystems-read' and args.namespaces == 3
    if args.namespaces < 2 or (args.namespaces != 2 and args.profile != "normal" and not probe):
        parser.error("additional namespaces exercise the normal I/O profile")
    run(args)
