#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise both survey boot entries and verify their reports with Linux tools."""

import argparse
import hashlib
import json
import re
from pathlib import Path
import subprocess
import tempfile
import time

from diagnostic_screen_test import decode_ppm, framebuffer_alphabet
from qemu_affinity import Qmp
from qemu_platform import GUEST_MEMORY_MIB, iommu_flags, native_wait_args, native_wait_profile
from smoke import LOCAL_QEMU
import uefi


def run_guest(args, work, image, entry, *, handoff, valid_marker=True, collision=False, untagged=False):
    name = entry
    if collision:
        name += '-requester-collision'
    elif untagged:
        name += '-untagged'
    elif not handoff:
        name += '-refused'
    elif not valid_marker:
        name += '-bad-marker'
    serial = (args.output / (name + '.serial')).resolve()
    serial.unlink(missing_ok=True)
    socket = work / 'qmp'
    socket.unlink(missing_ok=True)
    # Boot the same media on different PCI functions. The Tunix entry must
    # find its PARTUUID even when its controller was enumerated third.
    slot = 0x14 if collision else 0x15  # QEMU IVRS reports 00:14.0 as its I/O APIC.
    usb_bus = 'usb2' if entry == 'tunix' else 'usb0'
    extra_devices = []
    if args.extra_controllers:
        # Put the stick past the former eight-domain limit on one remapper.
        for extra in range(6):
            extra_devices.extend(('-device', f'qemu-xhci,id=extra{extra},addr={3 + extra:#x},msi=on,msix=on'))
    if args.extra_controllers and entry == 'tunix':
        # One stick, a hub and eight keyboards share the same controller.
        # This crosses the former eight-slot limit independently of PCI order.
        extra_devices.extend(('-device', 'usb-hub,id=keyhub,bus=usb2.0,port=2'))
        for port in range(1, 9):
            extra_devices.extend(('-device', f'usb-kbd,id=keys{port},bus=usb2.0,port=2.{port}'))
    command = [str(LOCAL_QEMU), '-machine', 'q35,kernel-irqchip=split', '-accel', 'kvm',
               *native_wait_args('host,migratable=off', native_wait_profile()),
               '-smp', str(args.cpus), '-m', str(GUEST_MEMORY_MIB), '-display', 'none', '-nic', 'none',
               '-monitor', 'none', '-serial', f'file:{serial}', '-no-reboot',
               '-qmp', f'unix:{socket},server=on,wait=off',
               '-device', 'qemu-xhci,id=usb0,addr=0x12,msi=on,msix=on',
               '-device', f'qemu-xhci,id=usb1,addr={slot:#x},msi=on,msix=on',
               '-device', 'qemu-xhci,id=usb2,addr=0x16,msi=on,msix=on',
               *extra_devices,
               '-drive', f'file={image},format=raw,if=none,id=stick',
               '-device', f'usb-storage,id=stickusb,bus={usb_bus}.0,port=1,drive=stick,bootindex=1',
               *iommu_flags('amd' if handoff else 'none', handoff and not untagged), *uefi.flags(args, work)]
    qemu_log = args.output / (name + '.qemu.log')
    with qemu_log.open('w') as log:
        process = subprocess.Popen(command, stdout=log, stderr=log)
        qmp = None
        try:
            qmp = Qmp(socket, process)
            deadline = time.monotonic() + 75

            def expect(marker):
                while time.monotonic() < deadline:
                    if serial.exists() and marker in serial.read_text(errors='replace'):
                        return
                    if process.poll() is not None:
                        break
                    time.sleep(.03)
                raise RuntimeError(f'{name} missed {marker!r}. See {serial} and {qemu_log}.')

            if entry == 'tunix':
                expect('Tunix native survey')
                qmp.command('human-monitor-command', {'command-line': 'sendkey down 40'})
                time.sleep(.08)
                qmp.command('human-monitor-command', {'command-line': 'sendkey ret 40'})
            if collision:
                expect('cannot isolate PCI requester=0xa0 from IVRS special source')
                expect('hardware/backing retained')
            elif untagged:
                expect('AMD USB handoff unavailable; firmware retains ownership')
                expect('Could not admit the results partition.')
            elif not handoff:
                expect('Could not admit the results partition.')
                # Serial can work even when PID 1 is invisible on a physical screen.
                capture = work / 'refusal.ppm'
                qmp.command('screendump', {'filename': str(capture)})
                screen, *_ = decode_ppm(capture.read_bytes(), framebuffer_alphabet(), full_screen=True)
                (args.output / 'refusal-screen.txt').write_text(screen)
                if 'Tunix survey stopped.' not in screen:
                    raise RuntimeError('root refusal missing from the survey framebuffer')
            elif entry == 'tunix' and not valid_marker:
                expect('Tunix survey root admission: Invalid argument.')
                if 'fsck: pass' in serial.read_text(errors='replace'):
                    raise RuntimeError('unverified Tunix root reached fsck')
            else:
                if entry == 'tunix':
                    expect('Tunix survey saved /surveys/')
                    if args.cpus > 1:
                        expect(f'smp: CPU={args.expected_online - 1} ')
                    if args.expected_online < args.cpus:
                        expect(f'{args.cpus} enabled CPUs; scheduling {args.expected_online} ')
                    if args.extra_controllers:
                        lines = serial.read_text(errors='replace').splitlines()
                        slots = set()
                        controllers = set()
                        for line in lines:
                            match = re.search(r'HID interfaces published controller=(\d+) slot=(\d+)', line)
                            if match:
                                controllers.add(match[1])
                                slots.add(match.groups())
                        if len(controllers) != 1 or len(slots) != 8:
                            raise RuntimeError(f'expected eight keyboards on one xHC, found {slots}')
                elif valid_marker:
                    expect('Linux survey complete.')
                else:
                    expect('Survey marker or results directory did not match.')
                if process.wait(timeout=15) != 0:
                    raise RuntimeError(f'{name} had an unsuccessful power-off')
        finally:
            if qmp:
                qmp.close()
            if process.poll() is None:
                process.terminate()
                process.wait(timeout=5)


def extract(work, image):
    table = json.loads(subprocess.check_output(['sfdisk', '--json', image]))['partitiontable']
    partition = table['partitions'][1]
    offset = partition['start'] * table['sectorsize']
    count = partition['size'] * table['sectorsize']
    volume = work / 'ext2'
    subprocess.run(['dd', f'if={image}', f'of={volume}', 'bs=1M',
                    'iflag=skip_bytes,count_bytes', f'skip={offset}', f'count={count}',
                    'conv=sparse', 'status=none'], check=True)
    return volume, offset


def verify(output):
    for name in ('tunix', 'linux'):
        candidates = sorted((output / 'surveys').glob(name + '-*'))
        if len(candidates) != 1:
            raise RuntimeError(f'expected one {name} run, found {len(candidates)}')
        report, = candidates
        if not (report / 'COMPLETE').is_file():
            raise RuntimeError(f'incomplete {name} survey')
        subprocess.run(['sha256sum', '--quiet', '-c', 'SHA256SUMS'], cwd=report, check=True)
        manifest = (report / 'manifest').read_text()
        if f'os={name}\n' not in manifest:
            raise RuntimeError('survey manifest has the wrong source')
        if name == 'linux':
            for table in ('APIC', 'MCFG', 'IVRS', 'FACP', 'DSDT'):
                if (report / 'acpi' / table).stat().st_size < 36:
                    raise RuntimeError(f'incomplete binary ACPI table {table}')
            for file in ('pci.txt', 'pci-tree.txt', 'pci-sysfs.txt', 'iommu-groups.txt', 'dmesg.txt'):
                if not (report / file).stat().st_size:
                    raise RuntimeError(f'incomplete Linux fixture report {file}')
        else:
            trace = (report / 'boot-transcript.txt').read_text()
            for marker in ('00 kernel entry', '18 PCI discovery', '19 IOMMU admission',
                           '21 userspace startup', 'DMA=active (default-deny)',
                           'IVRS bytes=', 'IVHD type=', 'scope=resolved'):
                if marker not in trace:
                    raise RuntimeError(f'boot transcript missing {marker}')
            for file in ('lscpu.json', 'lspci.json', 'lsblk.json', 'lsusb.json'):
                record = json.loads((report / file).read_text())
                if record['status'] != 'complete' or not record['records']:
                    raise RuntimeError(f'incomplete Tunix fixture report {file}')
                if file == 'lsblk.json' and not any(
                        dev['transport'] == 'usb' and dev['pci_valid'] and dev['slot'] == 0x16
                        for dev in record['records']):
                    raise RuntimeError('Tunix did not publish the stick on the third xHC')


def digest(path):
    with path.open('rb') as file:
        return hashlib.file_digest(file, 'sha256').hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--extra-controllers', action='store_true', help='place the stick on the ninth xHC')
    parser.add_argument('--cpus', type=int, default=2, help='number of guest CPUs')
    parser.add_argument('--expected-online', type=int, help='expected Tunix online CPUs (default: all)')
    uefi.arguments(parser)
    args = parser.parse_args()
    if args.expected_online is None:
        args.expected_online = args.cpus
    if not 1 <= args.expected_online <= args.cpus:
        parser.error('expected online CPUs must be between one and the guest CPU count')
    if not args.uefi:
        parser.error('the survey disk requires UEFI')
    args.output.mkdir(parents=True, exist_ok=True)
    args.output = Path(tempfile.mkdtemp(prefix='run-', dir=args.output)).resolve()
    with tempfile.TemporaryDirectory(prefix='survey-test-', dir=args.output) as tmp:
        work = Path(tmp).resolve()
        image = work / 'usb.img'
        subprocess.run(['cp', '--reflink=auto', '--sparse=always', args.image, image], check=True)
        # A flash drive can extend past the cloned backup GPT and end on a
        # sector boundary inside a cache page. Preserve both original GPTs.
        with image.open('r+b') as medium:
            medium.truncate(image.stat().st_size + 64 * 1024 * 1024 + 512)
        run_guest(args, work, image, 'linux', handoff=True)
        run_guest(args, work, image, 'tunix', handoff=True)
        before = digest(image)
        run_guest(args, work, image, 'tunix', handoff=True, collision=True)
        if digest(image) != before:
            raise RuntimeError('conflicting interrupt requester modified the image')
        run_guest(args, work, image, 'tunix', handoff=True, untagged=True)
        if digest(image) != before:
            raise RuntimeError('unqualified virtual firmware modified the image')
        run_guest(args, work, image, 'tunix', handoff=False)
        if digest(image) != before:
            raise RuntimeError('refused handoff modified the image')
        volume, offset = extract(work, image)
        subprocess.run(['e2fsck', '-fn', volume], check=True)
        with (args.output / 'extract.log').open('w') as log:
            subprocess.run(['debugfs', '-R', f'rdump /surveys {args.output}', volume],
                           check=True, stderr=log)
        verify(args.output)

        # Both entries must refuse a matching partition UUID with the wrong
        # contents. Removing the marker avoids changing the GPT itself.
        subprocess.run(['debugfs', '-w', '-R', 'rm /etc/tunix-survey-id', volume], check=True)
        subprocess.run(['dd', f'if={volume}', f'of={image}', 'bs=1M', 'oflag=seek_bytes',
                        f'seek={offset}', 'conv=notrunc,fsync', 'status=none'], check=True)
        before = digest(image)
        for entry in ('linux', 'tunix'):
            run_guest(args, work, image, entry, handoff=True, valid_marker=False)
            if digest(image) != before:
                raise RuntimeError(f'{entry} changed the image despite an invalid marker')
    print(f'PASS: both boot entries, ext2 checksums and write refusals. See {args.output}.')


if __name__ == '__main__':
    main()
