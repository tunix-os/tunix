#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Bidirectional recovery with the Linux ext4 driver on disposable KVM media."""
import argparse
import hashlib
import os
import re
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time

from qemu_platform import GUEST_MEMORY_MIB, native_wait_args, native_wait_profile
import root_image
import ext4_recovery
from smoke import LOCAL_QEMU
from storage_linux import initramfs


def cuts(work, test, block, mode):
    """Return committed, uncheckpointed snapshots from the real Tunix writer."""
    name = f'{block}-{mode}'
    image = work / 'scratch'
    trace = work / 'writes'
    with image.open('wb') as f:
        f.truncate(64 << 20)
    subprocess.run(['mkfs.ext4', '-Fq', '-b', str(block), '-O', 'fast_commit', image], check=True)
    if mode == 'ordered':
        ext4_recovery.force_boundary(image, block)
    subprocess.run([test, image, mode, trace], check=True)
    samples = []
    with trace.open('rb') as records, image.open('r+b', buffering=0) as raw:
        full = False
        while record := records.read(16):
            at, size = struct.unpack('<QQ', record)
            if size:
                payload = records.read(size)
                assert len(payload) == size
                raw.seek(at)
                raw.write(payload)
                if payload.startswith(bytes.fromhex('c03b399800000002')):
                    full = True
                continue
            if full and not samples:
                case, blocks = 'commit', 96
                if mode != 'ordered':
                    end = True
                else:
                    end = False
            elif at == 3:
                case, blocks, end = 'fast', 98, False
            elif at == 4:
                case, blocks, end = 'orphan', 98, True
            else:
                continue
            target = work / f'{name}-{case}.raw'
            subprocess.run(['cp', '--sparse=always', '--reflink=auto', image, target], check=True)
            chunk = bytes.fromhex('c03b3998') + bytes((i + 42) & 255 for i in range(4, 16 * block))
            samples.append((target, chunk * 6 + (blocks - 96) * chunk[:block]))
            if end:
                break
    assert len(samples) == (3 if mode == 'ordered' else 1)
    return samples


def run_linux(args, work, root, samples):
    """Only this guest sees /dev/nvme*. Every drive is a private regular file."""
    serial = args.output / 'linux.serial'
    # Linux allocates names in asynchronous probe order. Resolve NSID
    # instead of relying on the n<N> suffix to name a particular image.
    script = '''
trap 'echo EXT4_PEER_ERROR' EXIT
for file in /sys/block/nvme*/nsid; do
    disk=${file%/nsid}
    ln -s "/dev/${disk##*/}" "/tmp/ns$(cat "$file")"
done
'''
    for index, (image, contents) in enumerate(samples, start=2):
        digest = hashlib.sha256(contents).hexdigest()
        payload = '/mnt/part-*' if 'fast-group' in image.name else '/mnt/committed'

        script += f'''
echo Checking {image.name}
mount -t ext4 /tmp/ns{index} /mnt || {{ dmesg | tail -35; exit 1; }}
test "$(cat {payload} | sha256sum | cut -d ' ' -f 1)" = "{digest}"
test ! -e /mnt/discard
echo linux >/mnt/peer
umount /mnt
'''
    # Populate a previously clean Tunix root and leave both a synced file
    # and an open-but-unlinked file for the embedded checker to recover.
    script += '''
device="$(readlink /tmp/ns1)p1"
mount -t ext4 -o commit=60 "$device" /mnt
printf 'disk root ' >/mnt/var/persist
exec 3>/mnt/var/unlinked
echo orphan >&3
rm /mnt/var/unlinked
# Force the peer to rebuild a fragmented extent tree before consuming
# another file's ADD_RANGE. Its allocator must exclude all later ranges.
for i in 0 2 4 6 8; do
    printf "block-$i" | dd of=/mnt/var/linux-tree bs=4096 seek="$i" conv=notrunc
done
sync
printf 'tail' | dd of=/mnt/var/linux-tree bs=4096 seek=10 conv=notrunc,fsync
# Leave a fast-committed append which cannot be recovered just by
# processing the orphan file. Linux's FC counters prove which path ran.
echo persistence | dd of=/mnt/var/persist oflag=append conv=notrunc,fsync
cat "/proc/fs/ext4/${device##*/}/fc_info"
echo EXT4_PEER_READY
while :; do sleep 10; done
'''
    archive = initramfs(work, args.kernel.resolve(), script, builtin=args.builtin_kernel)
    command = [str(LOCAL_QEMU), '-machine', 'q35,kernel-irqchip=split', '-accel', 'kvm',
               *native_wait_args('host,migratable=off', native_wait_profile()),
               '-smp', '2', '-m', str(GUEST_MEMORY_MIB), '-display', 'none', '-monitor', 'none',
               '-serial', f'file:{serial}', '-no-reboot', '-nic', 'none',
               '-device', 'nvme,id=storage,serial=EXT4PEER', '-kernel', str(args.kernel),
               '-initrd', str(archive), '-append', 'console=ttyS0 rdinit=/init panic=-1']
    for n, image in enumerate([root] + [s[0] for s in samples], start=1):
        command += ['-drive', f'file={image},format=raw,if=none,id=d{n},cache=writeback',
                    '-device', f'nvme-ns,bus=storage,drive=d{n},nsid={n},shared=off']
    serial.unlink(missing_ok=True)
    with (args.output / 'linux.stderr').open('w') as errors, subprocess.Popen(
            command, stdout=errors, stderr=errors) as guest:
        try:
            deadline = time.monotonic() + 120
            while time.monotonic() < deadline:
                text = serial.read_text(errors='replace') if serial.exists() else ''
                if ('Kernel panic' in text or 'EXT4-fs error' in text or
                        'JBD2: Error' in text or 'EXT4_PEER_ERROR' in text or guest.poll() is not None):
                    raise RuntimeError(f'Linux recovery failed, see {serial}')
                if 'EXT4_PEER_READY' in text:
                    if not re.search(r'^[1-9][0-9]* commits', text, re.M):
                        raise RuntimeError(f'Linux did not issue a fast commit, see {serial}')
                    break
                time.sleep(.05)
            else:
                raise RuntimeError(f'Linux recovery timed out, see {serial}')
        finally:
            guest.kill()
            guest.wait(timeout=10)
    for image, _ in samples:
        subprocess.run(['e2fsck', '-fn', image], capture_output=True, check=True)
        contents = subprocess.check_output(['debugfs', '-R', 'cat /peer', image],
                                           stderr=subprocess.DEVNULL)
        assert contents == b'linux\n', image
    print(f'PASS: Linux kernel recovery, readback and clean unmount of {len(samples)} Tunix snapshots')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ('output', 'disk', 'executables', 'test'):
        parser.add_argument('--' + name, required=True, type=Path)
    parser.add_argument('--kernel', type=Path, default=Path('/boot/vmlinuz-' + os.uname().release))
    parser.add_argument('--builtin-kernel', action='store_true')
    parser.add_argument('--vendor', choices=('amd', 'intel'), default='amd')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output) as temp:
        work = Path(temp)
        samples = []
        for size in (1024, 2048, 4096):
            samples.append(ext4_recovery.fast_ranges(work, args.test, size))
            group = work / f'{size}-fast-group.raw'
            with group.open('xb') as image:
                image.truncate(64 << 20)
            subprocess.run(['mkfs.ext4', '-Fq', '-b', str(size), '-O', 'fast_commit', group],
                           check=True)
            subprocess.run([args.test, group, 'fast-group'], check=True)
            samples.append((group, ext4_recovery.group_payload(size, 4)))
            for mode in ('ordered', 'journal', 'writeback'):
                samples.extend(cuts(work, args.test, size, mode))
        root = work / 'root.img'
        root_image.create(root, args.executables, login='autologin', filesystem='ext4')
        # Make Linux append to an inode with a separate xattr block. Its
        # i_blocks must still include the xattr after rebuilding the tree.
        volume = work / 'partition'
        attribute = work / 'attribute'
        attribute.write_bytes(bytes(range(256)) * 4)
        with root.open('rb') as disk, volume.open('wb') as fs:
            header = disk.read(root_image.FIRST)
            root_image.copy_sparse(disk, fs, root_image.FIRST, 0)
        for change in ['write /dev/null /var/linux-tree',
                       f'ea_set -f {attribute} /var/linux-tree user.witness']:
            subprocess.run(['debugfs', '-w', '-R', change, volume], check=True)
        # Place Linux's next transaction two blocks from the end of its
        # full log. Fast-commit space follows separately, outside the ring.
        location, boundary = ext4_recovery.force_boundary(volume, 4096, stale=False)
        root_image.publish_volume(root, header, volume)
        run_linux(args, work, root, samples)
        with root.open('rb') as image:
            image.seek(root_image.FIRST + 1024 + 96)
            incompat, = struct.unpack('<I', image.read(4))
            assert incompat & 4, 'Linux journal not active'
            image.seek(root_image.FIRST + location + 28)
            start, = struct.unpack('>I', image.read(4))
            if start == boundary:
                print('Linux left a wrapped full transaction with fast commit active')
            else:
                print(f'Linux chose another recovery point ({start}, requested {boundary})')
        subprocess.run([sys.executable, 'tools/ahci_test.py', '--disk', str(args.disk),
                        '--executables', str(args.executables), '--root-source', str(root),
                        '--vendor', args.vendor, '--nic', '--profile', 'root', '--root-fs', 'ext4',
                        '--root-count', '2', '--output', str(args.output / 'tunix')], check=True)
        serial = args.output / 'tunix' / f'bios-{args.vendor}-root-nic.serial'
        assert 'recovering journal' in serial.read_text(errors='replace')
        recovered = serial.with_suffix('.ext4.raw')
        expected = bytearray(10 * 4096)
        for i in range(0, 10, 2):
            expected[i * 4096:i * 4096 + 7] = f'block-{i}'.encode()
        assert ext4_recovery.read_file(recovered, '/var/linux-tree') == expected + b'tail'
        witness = work / 'witness'
        subprocess.run(['debugfs', '-R', f'ea_get -f {witness} /var/linux-tree user.witness',
                        recovered], check=True)
        assert witness.read_bytes() == attribute.read_bytes()
        print('PASS: Tunix recovered Linux fast commits, fragmented extents, external xattr '
              'and open orphan')


if __name__ == '__main__':
    main()
