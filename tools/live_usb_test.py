#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Qualify a normal demo-login live USB with only a USB keyboard and disk."""

import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile

from smoke import LOCAL_QEMU
from usb_image import MIB
from usb_storage_test import boot, copy_range
import uefi


def partition_table(disk):
    return json.loads(subprocess.check_output(['sfdisk', '--json', disk]))['partitiontable']


def filesystem_uuid(volume):
    return subprocess.check_output(['blkid', '-p', '-s', 'UUID', '-o', 'value', volume]).strip()


def grow_root(stick, volume):
    # Repair the cloned backup GPT and extend partition 2 without moving it.
    subprocess.run(['sgdisk', '-e', stick], check=True)
    before = partition_table(stick)
    esp, root = before['partitions']
    sector = before['sectorsize']
    start = root['start'] * sector
    old_size = root['size'] * sector
    sectors = before['lastlba'] - root['start'] + 1
    subprocess.run(['sfdisk', '--no-reread', '--no-tell-kernel', '--wipe', 'never',
                    '--wipe-partitions', 'never', '-N', '2', stick],
                   input=f'size={sectors}\n', text=True, check=True, stdout=subprocess.DEVNULL)
    after = partition_table(stick)
    if after['id'] != before['id'] or after['partitions'] != [esp, dict(root, size=sectors)]:
        raise RuntimeError('partition resize changed the disk or partition identity')
    subprocess.run(['sgdisk', '-v', stick], check=True)

    # Run the same e2fsprogs tools used by GParted against a detached copy, avoiding
    # loop devices or writes to any host device.
    copy_range(stick, volume, start, 0, old_size)
    original_uuid = filesystem_uuid(volume)
    filesystem = subprocess.check_output(
        ['blkid', '-p', '-s', 'TYPE', '-o', 'value', volume], text=True).strip()
    if filesystem not in ('ext2', 'ext4'):
        raise ValueError(f'unexpected root filesystem {filesystem}')
    subprocess.run(['e2fsck', '-fn', volume], check=True)
    new_size = sectors * sector
    with volume.open('r+b') as image:
        image.truncate(new_size)
    subprocess.run(['resize2fs', volume], check=True)
    if filesystem_uuid(volume) != original_uuid:
        raise RuntimeError('resize2fs changed the filesystem UUID')
    # Clear the old extent so the sparse copy also replaces blocks now zeroed.
    subprocess.run(['fallocate', '--punch-hole', '--keep-size', '--offset', str(start),
                    '--length', str(new_size), stick], check=True)
    copy_range(volume, stick, 0, start, new_size)
    volume.unlink()
    return start, old_size, new_size, filesystem


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--image', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--media-size-bytes', type=int, help='capacity of the simulated USB stick')
    parser.add_argument('--qemu', type=Path, default=LOCAL_QEMU)
    parser.add_argument('--vendor', choices=('amd', 'intel'), default='amd')
    uefi.arguments(parser)
    args = parser.parse_args()
    if not args.uefi:
        parser.error('the live USB requires UEFI')
    args.high_speed = False
    args.vcpu_pins = None
    args.root_sector = 512
    image_size = args.image.stat().st_size
    media_size = (image_size + 384 * MIB + args.root_sector
                  if args.media_size_bytes is None else args.media_size_bytes)
    if media_size <= image_size or media_size % args.root_sector:
        parser.error('simulated media must be larger than the image and sector-aligned')
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='live-usb-test-', dir=args.output) as directory:
        work = Path(directory).resolve()
        stick = work / 'usb.img'
        subprocess.run(['cp', '--reflink=auto', '--sparse=always', args.image, stick], check=True)
        # Model flashing to larger media and resizing in Linux before booting.
        with stick.open('r+b') as medium:
            medium.truncate(media_size)
        volume = work / 'volume'
        first, old_size, size, args.filesystem = grow_root(stick, volume)

        def boot_and_check(number):
            def check(process, _qmp, send, wait, transcript, _placement):
                wait(' login: ', timeout=90)
                start = len(transcript())
                send('root')
                wait('Password: ', start)
                start = len(transcript())
                send('')
                wait('root@tunix', start)
                start = len(transcript())
                send('echo $0')
                wait('\n-zsh', start)
                if number == 1:
                    start = len(transcript())
                    send('df -k /')
                    output = wait('% /', start)[start:]
                    row = re.search(r'^\S+\s+(\d+)\s+\d+\s+\d+\s+\d+% /\r?$', output, re.M)
                    if row is None or int(row[1]) * 1024 <= old_size:
                        raise RuntimeError('df did not report the larger root after offline resize')
                    start = len(transcript())
                    send('gcc --version')
                    wait('gcc (GCC)', start)
                    send('echo tunix-live-usb-persisted >/root/live-usb-check')
                start = len(transcript())
                send('cat /root/live-usb-check')
                wait('\ntunix-live-usb-persisted', start)
                start = len(transcript())
                send('/bin/shutdown')
                wait('filesystems frozen and clean; ACPI', start)
                if process.wait(timeout=15):
                    raise RuntimeError('ACPI power-off failed')

            boot(args, work, stick, number, check, wait_for_fixture=False)

        boot_and_check(1)
        boot_and_check(2)
        copy_range(stick, volume, first, 0, size)
        subprocess.run(['e2fsck', '-fn', volume], check=True)
        saved = subprocess.check_output(['debugfs', '-R', 'cat /root/live-usb-check', volume])
        if saved != b'tunix-live-usb-persisted\n':
            raise RuntimeError('unexpected data on the USB root')
    print(f'PASS: offline GPT/{args.filesystem} growth before first boot, USB login, zsh, GCC and persistence')


if __name__ == '__main__':
    main()
