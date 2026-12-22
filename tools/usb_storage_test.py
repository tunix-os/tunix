#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Boot one GPT USB stick, exercise ext2 I/O, and verify it across reboot."""
import argparse
import hashlib
import json
from pathlib import Path
import random
import struct
import subprocess
import tempfile
import time

from qemu_affinity import (Qmp, cpu_list, host_topology, pin_helpers, pin_vcpus,
                           validate_pins, verify_affinity)
from qemu_platform import GUEST_MEMORY_MIB, iommu_flags, native_wait_args, native_wait_profile
from smoke import LOCAL_QEMU, SGR
import root_image
import uefi

PARTUUID = '40bf87b9-746d-46e7-896a-3cd9e1cbaa29'
PAYLOAD_MIB = 64


def run(*args):
    subprocess.run(args, check=True, stdout=subprocess.DEVNULL)


def copy_range(source, target, first, offset, size):
    run('dd', f'if={source}', f'of={target}', 'bs=1M',
        'iflag=skip_bytes,count_bytes', 'oflag=seek_bytes', f'skip={first}',
        f'seek={offset}', f'count={size}', 'conv=notrunc,sparse', 'status=none')


def make_stick(esp, root, stick, sector):
    first = root_image.FIRST
    esp_bytes = esp.stat().st_size - first
    root_bytes = root.stat().st_size - first
    if sector != 512:
        # The separate firmware LUN provides the 512-byte-sector ESP.
        esp_bytes = 0
    root_offset = first + esp_bytes
    root_end = root_offset + root_bytes
    with stick.open('wb') as image:
        image.truncate(root_end + first)
    layout = 'label: gpt\nunit: sectors\n'
    if esp_bytes:
        layout += f'1 : start={first // sector}, size={esp_bytes // sector}, type=U\n'
    layout += f'2 : start={root_offset // sector}, size={root_bytes // sector}, type=L, uuid={PARTUUID}\n'
    subprocess.run(['sfdisk', '--sector-size', str(sector), str(stick)], input=layout,
                   text=True, stdout=subprocess.DEVNULL, check=True)
    if esp_bytes:
        copy_range(esp, stick, first, first, esp_bytes)
    copy_range(root, stick, first, root_offset, root_bytes)
    return root_offset, root_bytes


def boot(args, work, stick, number, check, peer=None, *, wait_for_fixture=True):
    serial = args.output / f'boot-{number}.serial'
    serial.unlink(missing_ok=True)
    socket = work / 'qmp'
    socket.unlink(missing_ok=True)
    controller = 'qemu-xhci,id=usb,msi=on,msix=off'
    if args.high_speed:
        controller += ',p3=0'
    command = [str(args.qemu), '-machine', 'q35,kernel-irqchip=split,i8042=off', '-accel', 'kvm',
               *native_wait_args('host,migratable=off', native_wait_profile()),
               '-smp', '2', '-m', str(GUEST_MEMORY_MIB), '-display', 'none', '-nic', 'none',
               '-monitor', 'none', '-serial', f'file:{serial.resolve()}',
               '-qmp', f'unix:{socket},server=on,wait=off', '-no-reboot',
               '-device', controller, '-device', 'usb-kbd,id=keys,bus=usb.0,port=3',
               '-drive', f'file={stick},format=raw,if=none,id=stick',
               '-device', 'usb-storage,id=stickusb,bus=usb.0,port=1,drive=stick,bootindex=1',
               *iommu_flags(args.vendor), *uefi.flags(args, work)]
    if args.high_speed:
        # Load GRUB from the EFI image on LUN 0 and mount the root on LUN 1.
        # A successful persistence check proves reads, writes
        # and flushes continue addressing that LUN after initial discovery.
        at = command.index('usb-storage,id=stickusb,bus=usb.0,port=1,drive=stick,bootindex=1')
        command[at:at + 1] = ['usb-bot,id=stickusb,bus=usb.0,port=1',
                              '-drive', f'file={args.disk},format=raw,if=none,id=efi,readonly=on',
                              '-device', 'scsi-hd,bus=stickusb.0,scsi-id=0,lun=0,drive=efi,bootindex=1',
                              '-device', f'scsi-hd,bus=stickusb.0,scsi-id=0,lun=1,drive=stick,'
                                         f'logical_block_size={args.root_sector},physical_block_size={args.root_sector}']
    if peer:
        command += ['-object', 'throttle-group,id=peerlimit,x-bps-read=4194304',
                    '-blockdev', f'driver=file,filename={peer},node-name=peerfile,read-only=on',
                    '-blockdev', 'driver=raw,file=peerfile,node-name=peerraw,read-only=on',
                    '-blockdev', 'driver=throttle,file=peerraw,throttle-group=peerlimit,'
                                 'node-name=peer,read-only=on']
    if args.vcpu_pins:
        helpers = ','.join(str(cpu) for cpu in args.helper_cpus)
        command = ['taskset', '-c', helpers, *command, '-S']
    log_path = args.output / f'boot-{number}.qemu.log'
    with log_path.open('w') as log:
        process = subprocess.Popen(command, stdout=log, stderr=log)
        qmp = None
        affinity = None
        try:
            qmp = Qmp(socket, process)
            if args.vcpu_pins:
                affinity = pin_vcpus(qmp, process, args.vcpu_pins, args.helper_cpus)
                qmp.command('cont')

            def transcript():
                return SGR.sub(b'', serial.read_bytes()).decode(errors='replace') if serial.exists() else ''

            def wait_for(marker, first=0, timeout=60):
                deadline = time.monotonic() + timeout
                while time.monotonic() < deadline:
                    text = transcript()
                    if marker in text[first:]:
                        return text
                    if process.poll() is not None or any(s in text for s in (
                            '[panic]', 'root: disk refused', 'controller contained')):
                        break
                    time.sleep(.01)
                raise RuntimeError(f'Boot {number} did not reach {marker!r}. See {serial} and {log_path}.')

            if wait_for_fixture:
                wait_for('disk-root: disk executable, devfs, recovery and persistent write passed')
                wait_for('tunix$ ')
            else:
                wait_for(f"root: {getattr(args, 'filesystem', 'ext2')} root active")
            speed = 3 if args.high_speed else 4
            if f'sector-bytes={args.root_sector} writable=1 speed={speed}' not in transcript():
                raise RuntimeError(f'Unexpected USB speed or write protection. See {serial}.')
            def check_placement():
                if affinity is not None:
                    pin_helpers(process, affinity)
                    affinity['verified'] = verify_affinity(process, affinity)
                    (args.output / f'boot-{number}.affinity.json').write_text(
                        json.dumps(affinity, indent=2) + '\n')

            def send(line):
                keys = {' ': 'spc', '/': 'slash', '-': 'minus', '>': 'shift-dot', '$': 'shift-4',
                        ';': 'semicolon', '.': 'dot', '_': 'shift-minus', '&': 'shift-7'}
                for char in line:
                    qmp.command('human-monitor-command',
                                {'command-line': f'sendkey {keys.get(char, char)} 12'})
                    time.sleep(.023)
                start = time.monotonic()
                qmp.command('human-monitor-command', {'command-line': 'sendkey ret 12'})
                return start

            check_placement()
            check(process, qmp, send, wait_for, transcript, check_placement)
        finally:
            if qmp:
                qmp.close()
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=5)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--programs', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--qemu', type=Path, default=LOCAL_QEMU)
    parser.add_argument('--vendor', choices=('amd', 'intel'), required=True)
    parser.add_argument('--root-sector', type=int, choices=(512, 1024, 2048, 4096), default=512)
    parser.add_argument('--peer-sector', type=int, choices=(512, 1024, 2048, 4096), default=4096)
    parser.add_argument('--high-speed', action='store_true')
    parser.add_argument('--vcpu-pins', type=cpu_list)
    parser.add_argument('--helper-cpus', type=cpu_list)
    uefi.arguments(parser)
    args = parser.parse_args()
    if args.root_sector != 512 and not args.high_speed:
        parser.error('non-512 root sectors require the split firmware/root LUN fixture (--high-speed)')
    if not args.uefi:
        parser.error('the removable stick fixture requires UEFI')
    if args.vcpu_pins or args.helper_cpus:
        if len(args.vcpu_pins or []) != 2 or not args.helper_cpus:
            parser.error('provide two vCPU pins and a separate helper CPU set')
        validate_pins(args.vcpu_pins, args.helper_cpus, host_topology())
    args.output.mkdir(parents=True, exist_ok=True)
    metrics = {}
    (args.output / 'result.json').unlink(missing_ok=True)
    with tempfile.TemporaryDirectory(prefix='tunix-usb-storage-') as tmp:
        work = Path(tmp)
        payload = work / 'payload'
        rng = random.Random(43)
        with payload.open('wb') as file:
            for _ in range(PAYLOAD_MIB):
                file.write(rng.randbytes(1 << 20))
        root = work / 'root'
        root_image.create(root, args.programs, 'busybox', size_mb=512, login='autologin',
                          filesystem='ext2', fixture_files=[(payload, 'var/usb-source')])
        stick = work / 'stick.img'
        offset, size = make_stick(args.disk, root, stick, args.root_sector)

        def stats(qmp):
            values = qmp.command('query-blockstats')
            return next(entry['stats'] for entry in values if entry.get('device') == 'stick')

        def write(process, qmp, send, wait, transcript, check_placement):
            before = stats(qmp)
            first = len(transcript())
            start = send('cat /var/usb-source > /var/usb-copy')
            wait('tunix$ ', first)
            metrics['copy_s'] = time.monotonic() - start
            metrics['qemu_io_before_copy'] = before
            metrics['qemu_io_after_copy'] = stats(qmp)
            check_placement()
            first = len(transcript())
            send('/bin/reboot')
            wait('filesystems frozen and clean; ACPI', first)
            # The ACPI reset exits the VM. Await it before booting the same bytes.
            process.wait(timeout=15)

        def unplug(qmp, send, wait, transcript):
            def add(unit):
                first = len(transcript())
                qmp.command('device_add', {'driver': 'usb-storage', 'id': 'peerusb',
                                           'bus': 'usb.0', 'port': '2', 'drive': 'peer',
                                           'logical_block_size': args.peer_sector,
                                           'physical_block_size': args.peer_sector})
                text = wait(f'usb-storage: unit={unit} ', first)
                if f'sector-bytes={args.peer_sector} writable=0' not in text[first:]:
                    raise RuntimeError('USB peer geometry or write protection differs')

            add(2)
            first = len(transcript())
            send('mkdir /mnt/peer; mount -t ext2 -o ro disk1p1 /mnt/peer')
            text = wait('tunix$ ', first)
            if 'mount:' in text[first:]:
                raise RuntimeError('USB peer mount failed')

            first = len(transcript())
            # The throttled stream stays active for many seconds. Wait for
            # actual backend reads before cutting the cable.
            def peer_stats():
                return next(entry['stats'] for entry in qmp.command('query-blockstats')
                            if entry.get('node-name') == 'peer')

            initial = peer_stats()['rd_bytes']
            send('cat /mnt/peer/var/usb-source > /dev/null')
            deadline = time.monotonic() + 5
            while peer_stats()['rd_bytes'] <= initial:
                if time.monotonic() >= deadline:
                    raise RuntimeError('USB peer read did not reach the backend')
                time.sleep(.01)
            qmp.command('device_del', {'id': 'peerusb'})
            wait('slot retired controller=0', first)
            wait('tunix$ ', first)
            if 'cat:' not in transcript()[first:]:
                raise RuntimeError('interrupted USB read reported success')

            add(4)
            first = len(transcript())
            send('umount /mnt/peer; mount -t ext2 -o ro disk2p1 /mnt/peer')
            text = wait('tunix$ ', first)
            if 'mount:' in text[first:]:
                raise RuntimeError('replacement USB disk could not be mounted')
            first = len(transcript())
            send('cat /mnt/peer/etc/fstab > /dev/null && echo peer-ok')
            wait('\r\npeer-ok', first)
            first = len(transcript())
            send('umount /mnt/peer')
            wait('tunix$ ', first)
            metrics['hot_unplug_during_io_and_reconnect'] = True

        def read(process, qmp, send, wait, transcript, check_placement):
            first = len(transcript())
            before = stats(qmp)
            start = send('cat /var/usb-copy > /dev/null')
            wait('tunix$ ', first)
            metrics['read_s'] = time.monotonic() - start
            metrics['qemu_io_before_read'] = before
            metrics['qemu_io_after_read'] = stats(qmp)
            check_placement()
            if not args.high_speed:
                unplug(qmp, send, wait, transcript)
            first = len(transcript())
            send('/bin/shutdown')
            wait('filesystems frozen and clean; ACPI', first)
            process.wait(timeout=15)

        boot(args, work, stick, 1, write)
        if not args.high_speed:
            # Express the same ext2 byte extent in the peer’s logical sectors.
            with root.open('r+b') as file:
                file.seek(454)
                file.write(struct.pack('<II', root_image.FIRST // args.peer_sector, size // args.peer_sector))
        boot(args, work, stick, 2, read, None if args.high_speed else root)
        volume = work / 'volume'
        copy_range(stick, volume, offset, 0, size)
        run('e2fsck', '-fn', volume)
        saved = work / 'saved'
        run('debugfs', '-R', f'dump /var/usb-copy {saved}', volume)
        with payload.open('rb') as before, saved.open('rb') as after:
            expected = hashlib.file_digest(before, 'sha256').hexdigest()
            if hashlib.file_digest(after, 'sha256').hexdigest() != expected:
                raise RuntimeError('USB ext2 persisted payload differs')
        markers = subprocess.check_output(['debugfs', '-R', 'cat /var/persist', volume])
        if markers != b'disk root persistence\n' * 2:
            raise RuntimeError('USB root did not persist both boot markers')
        for operation in ('copy', 'read'):
            before = metrics[f'qemu_io_before_{operation}']
            after = metrics[f'qemu_io_after_{operation}']
            if after['rd_bytes'] - before['rd_bytes'] < PAYLOAD_MIB << 20:
                raise RuntimeError(f'{operation} did not fetch the full payload from USB')
        metrics['sha256'] = expected
        (args.output / 'result.json').write_text(json.dumps(metrics, indent=2) + '\n')
    print(f'PASS USB stick UEFI boot, ext2 write/reboot/read and Linux fsck ({PAYLOAD_MIB} MiB)')


if __name__ == '__main__':
    main()
