#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Boot a signed device manager on a disposable root and drive real hotplug through QMP."""
import argparse
import json
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import time

from qemu_affinity import Qmp
from qemu_platform import GUEST_MEMORY_MIB, iommu_flags, native_wait_args, native_wait_profile
from smoke import LOCAL_QEMU, SGR
import pci_group_fixture
import root_image
import uefi


def run(args, work):
    programs = args.build / 'userspace'
    boot = args.build / 'images' / ('tunix-uefi.img' if args.uefi else 'tunix.img')
    label = ('uefi-' if args.uefi else 'bios-') + args.vendor
    output = args.build / 'results' / label
    output.mkdir(parents=True, exist_ok=True)
    serial = output / 'devices.serial'
    serial.unlink(missing_ok=True)
    rules = work / '80-local.rules'
    rules.write_text('kind=pci candidate=e1000e-drv driver=embedded alias=ethernet\n'
                     'kind=disk transport=ahci mode=0440 gid=123 alias=system-disk\n'
                     'kind=partition transport=ahci alias=root-volume\n')
    disk = work / 'root.img'
    fixtures = [(rules, 'etc/device-rules.d/80-local.rules', 0o644),
                (programs / 'libc.so.1', 'lib/libc.so.1', 0o755),
                (programs / 'device-check.elf', 'bin/device-check', 0o755)]
    root_image.create(disk, programs, 'busybox', login='autologin', size_mb=256,
                      fixture_files=fixtures)
    peer = work / 'peer.img'
    subprocess.run(['cp', '--sparse=always', '--reflink=auto', disk, peer], check=True)
    if not args.uefi:
        # A nonadjacent MBR slot is a sibling of the writable clone. It
        # remains present throughout an edit confined to partition one.
        first = peer.stat().st_size // 512
        with peer.open('r+b') as data:
            data.truncate((first + 4096) * 512)
            data.seek(446 + 2 * 16)
            data.write(struct.pack('<4xB3xII', 0x83, first, 4096))
    socket = work / 'qmp'
    qtest = work / 'qtest'
    # Exercise both the frozen probe and a mutable volume. The guest only
    # edits this disposable copy after the hotplug and clone identity checks.
    readonly = 'on' if args.uefi else 'off'
    command = [str(args.qemu), '-machine', 'q35,kernel-irqchip=split,i8042=off',
               '-accel', 'kvm', *native_wait_args('host,migratable=off', native_wait_profile()),
               '-smp', '2', '-m', str(GUEST_MEMORY_MIB), '-display', 'none', '-nic', 'none',
               '-monitor', 'none', '-serial', f'file:{serial}', '-no-reboot',
               '-qmp', f'unix:{socket},server=on,wait=off', '-S',
               '-qtest', f'unix:{qtest},server=on,wait=off', '-qtest-log', '/dev/null',
               '-drive', f'file={boot},format=raw,if=ide,index=0,snapshot=on', '-boot', 'c',
               '-device', 'pcie-root-port,id=storageport,bus=pcie.0,addr=5,chassis=5',
               '-device', 'ich9-ahci,id=storage,bus=storageport,addr=0',
               '-drive', f'file={disk},format=raw,if=none,id=data',
               '-device', 'ide-hd,drive=data,bus=storage.0,logical_block_size=512,physical_block_size=4096',
               '-device', 'pcie-root-port,id=nicport,bus=pcie.0,addr=3,chassis=3',
               '-device', 'e1000e,bus=nicport,addr=0,romfile=,mac=52:54:00:12:34:56',
               '-device', 'pcie-root-port,id=usbport,bus=pcie.0,addr=6,chassis=6',
               '-device', 'qemu-xhci,id=usb,bus=usbport,addr=0,msi=on,msix=off',
               '-device', 'usb-kbd,id=keys,bus=usb.0,port=1',
               *(['-device', 'usb-hub,id=hub,bus=usb.0,port=2,ports=4'] if args.uefi else []),
               '-blockdev', f'driver=file,filename={peer},node-name=peerfile,read-only={readonly}',
               '-blockdev', f'driver=raw,file=peerfile,node-name=peer,read-only={readonly}',
               *iommu_flags(args.vendor), *uefi.flags(args, work)]
    (output / 'command.json').write_text(json.dumps(command, indent=2) + '\n')
    with (output / 'qemu.log').open('w') as log:
        process = subprocess.Popen(command, stdout=log, stderr=log)
        qmp = None
        try:
            acs = pci_group_fixture.configure(qtest, True, ports=(3, 5, 6))
            (output / 'acs.json').write_text(json.dumps(acs, indent=2) + '\n')
            qmp = Qmp(socket, process)
            qmp.command('cont')

            def text():
                if not serial.exists():
                    return ''
                return SGR.sub(b'', serial.read_bytes()).decode(errors='replace').replace('\r', '')

            def wait(marker, start=0, seconds=45):
                pattern = re.compile(re.escape(marker)) if isinstance(marker, str) else marker
                deadline = time.monotonic() + seconds
                while time.monotonic() < deadline:
                    output = text()
                    if process.poll() is not None or any(x in output for x in (
                            '[panic]', 'root: disk refused', 'controller contained',
                            'device-check: FAIL', 'device policy unavailable')):
                        break
                    if pattern.search(output, start):
                        return output[start:]
                    time.sleep(.02)
                raise RuntimeError(f"Boot did not reach {marker!r}. See {serial}.")

            def send(line):
                special = {' ': 'spc', '-': 'minus', '/': 'slash', '.': 'dot', ';': 'semicolon'}
                start = len(text())
                for key in [special.get(c, c) for c in line] + ['ret']:
                    qmp.command('human-monitor-command', {'command-line': f'sendkey {key} 12'})
                    time.sleep(.032)
                return start

            wait('init: signed device service ready')
            wait('tunix$ ')
            for line, marker in [('settle', ''), ('tree', ' input /dev/input/'),
                                 ('list partition', ' partition /dev/disk'),
                                 ('drivers', 'candidate=e1000e-drv rule=embedded bound=e1000e-drv'),
                                 ('info /dev/by-name/root-volume', 'PARTUUID='),
                                 ('info /dev/by-name/system-disk', 'mode=0440 uid=0 gid=123')]:
                result = wait('tunix$ ', send('devctl ' + line))
                if marker not in result or 'devctl:' in result:
                    raise RuntimeError(f'devctl {line} failed, see {serial}')
            start = send('device-check')
            mouse = {'driver': 'usb-mouse', 'bus': 'usb.0', 'port': '2.1' if args.uefi else '2'}
            wait('device-check: plug mouse', start)
            qmp.command('device_add', dict(mouse, id='mouse'))
            wait('device-check: unplug mouse', start)
            qmp.command('device_del', {'id': 'mouse'})
            wait('device-check: replug mouse', start)
            qmp.command('device_add', dict(mouse, id='replacement'))
            wait('device-check: plug clone', start)
            qmp.command('device_add', {'driver': 'usb-storage', 'id': 'drive',
                                       'bus': 'usb.0', 'port': '3', 'drive': 'peer'})
            cloning = wait('device-check: unplug clone', start)
            if not args.uefi and 'device-check: raw and layout changes passed' not in cloning:
                raise RuntimeError(f'Missing writable disk test, see {serial}')
            qmp.command('device_del', {'id': 'drive'})
            wait('device-check: all passed', start)
            wait('tunix$ ', start)
            # Exercise an ordinary blocking reader too. The input child goes
            # away with the USB device but cannot leak into this filtered view.
            start = send('devctl monitor usb')
            wait('devctl: monitoring from sequence', start)
            qmp.command('device_del', {'id': 'replacement'})
            removal = re.compile(
                r' removing (\d+) usb /dev/usb/usb(\d+) .*? remove \1 usb /dev/usb/usb\2 ', re.S)
            if ' input /dev/' in wait(removal, start):
                raise RuntimeError(f'Unexpected USB event sequence, see {serial}')
            qmp.command('human-monitor-command', {'command-line': 'sendkey ctrl-c 30'})
            wait('tunix$ ', start)
            print(f'PASS: {label} device inventory, policy and hotplug')
        finally:
            if qmp:
                qmp.close()
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=10)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build', type=Path, required=True)
    parser.add_argument('--vendor', choices=('amd', 'intel'), required=True)
    parser.add_argument('--qemu', type=Path, default=LOCAL_QEMU)
    uefi.arguments(parser)
    args = parser.parse_args()
    args.build = args.build.resolve()
    with tempfile.TemporaryDirectory(prefix='devtest-', dir=args.build) as directory:
        run(args, Path(directory))


if __name__ == '__main__':
    main()
