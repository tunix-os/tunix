# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise the real USB, udev, UDisks2, Wayland, storage broker and ext4 paths."""
import shutil
import struct
import subprocess
import time

from iommu_test import qmp_commands
from root_image import FIRST, MIB, FILESYSTEM_FEATURES


def device_image(work):
    """Use a private regular file. No loop devices or host mounts."""
    raw = work / 'media-volume'
    disk = work / 'media.img'
    tree = work / 'media-tree'
    (tree / 'check').mkdir(parents=True)
    (tree / 'check').chmod(0o777)
    with raw.open('wb') as volume:
        volume.truncate(64 * MIB)
    subprocess.run(['mke2fs', '-q', '-F', '-t', 'ext4', '-b', '4096', '-I', '256',
                    '-m', '0', '-O', FILESYSTEM_FEATURES['ext4'], '-d', tree, raw], check=True)
    boot = bytearray(FIRST)
    boot[510:512] = b'\x55\xaa'
    boot[450] = 0x83
    struct.pack_into('<II', boot, 454, FIRST // 512, raw.stat().st_size // 512)
    with disk.open('wb') as out, raw.open('rb') as src:
        out.write(boot)
        shutil.copyfileobj(src, out)
    return disk, raw


def check_media(desktop):
    disk, raw = device_image(desktop.work)

    def qmp(name, **args):
        qmp_commands(desktop.qmp, [(name, args)])

    def mark(index):
        desktop.expect((18, 201, index), minimum=200, timeout=15)

    def capture(name):
        width, height, pixels = desktop.frame()
        subprocess.run(['convert', 'ppm:-', str(desktop.serial.with_suffix(f'.{name}.png'))],
                       input=f'P6\n{width} {height}\n255\n'.encode() + pixels, check=True)

    def prompt(visible=True):
        width, height, _ = desktop.frame()
        top = (height - 92) // 4
        desktop.expect((104, 220, 236), minimum=width, rows=(top, top + 3), visible=visible)

    def approve(key='alt-y'):
        prompt()
        if key == 'esc':
            capture('media-prompt')
        # Completion of the frame arms the compositor, not input delivery.
        time.sleep(.08)
        desktop.keyboard.key(key)

    def plug():
        qmp('device_add', driver='usb-storage', id='removable', bus='usb.0', port='2',
            drive='media')

    qmp('blockdev-add', driver='raw', file={'driver': 'file', 'filename': str(disk.absolute())},
        **{'node-name': 'media'})
    desktop.keyboard.type_text('dbus-media-probe\n')
    mark(150)
    plug()
    mark(151)
    approve('esc')
    mark(161)
    approve()
    mark(152)
    width, _ = desktop.open_dashboard()
    capture('media')
    desktop.move_to(width - 270, 202)
    desktop.button('left')
    approve()
    for step in range(153, 157):
        mark(step)
        approve()
    mark(157)
    qmp('device_del', id='removable')
    mark(158)
    plug()
    mark(159)
    prompt()
    qmp('device_del', id='removable')
    mark(160)
    prompt(visible=False)
    qmp('blockdev-del', **{'node-name': 'media'})
    with disk.open('rb') as src, raw.open('wb') as out:
        src.seek(FIRST)
        shutil.copyfileobj(src, out)
    check = subprocess.run(['e2fsck', '-fn', raw], stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    desktop.serial.with_suffix('.media-fsck.txt').write_bytes(check.stdout)
    check.check_returncode()
    contents = subprocess.run(['debugfs', '-R', 'cat /check/proof', raw], check=True,
                              capture_output=True).stdout
    if contents != b'complete\n':
        raise RuntimeError('unmounted media did not retain exact application bytes')
    print('PASS: USB discovery, denial, path confinement, ro/rw, busy and clean unmount, replug and prompt cancellation')
