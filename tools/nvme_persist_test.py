#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Check guarded NVMe boots against disposable GPT media, including interrupted roots."""
from qemu_platform import GUEST_MEMORY_MIB, native_wait_args, native_wait_profile
import argparse
import hashlib
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import time
import uuid
import zlib
from smoke import LOCAL_QEMU, SGR
from qemu_affinity import Qmp
from terminal_fixture import Keyboard
import pci_group_fixture
import root_image
import uefi


def fixture(work, part, fs, filesystem, programs=None):
    volume = work / 'volume.img'
    with volume.open('wb') as out:
        out.truncate(256 << 20)
    extra = []
    features = root_image.FILESYSTEM_FEATURES[filesystem]
    if filesystem == 'ext2':
        features += ',resize_inode,dir_index'
    if programs:
        tree = work / 'tree'
        inventory = root_image.stage_tree(programs, tree, root_uuid=fs, filesystem=filesystem,
                                          login='autologin')
        extra = ['-d', str(tree)]
    subprocess.run(['mke2fs', '-q', '-F', '-t', filesystem, '-b', '4096', '-L', 'TUNIX',
                    '-U', str(uuid.UUID(hex=fs)), '-O', features, *extra, str(volume)], check=True)
    if programs:
        root_image.finalize_volume(volume, tree, inventory, work)
    first, size = 2048, (260 << 20) // 512
    count = volume.stat().st_size // 512
    data = bytearray(size * 512)
    data[510:512] = b'\x55\xaa'
    data[450] = 0xee
    struct.pack_into('<II', data, 454, 1, size - 1)
    entries = bytearray(16384)
    entries[256:272] = uuid.UUID('0fc63daf-8483-4772-8e79-3d69d8477de4').bytes_le
    entries[272:288] = bytes.fromhex(part)
    struct.pack_into('<QQQ', entries, 288, first, first + count - 1, 0)
    for current, other, table in ((1, size-1, 2), (size-1, 1, size-33)):
        header = bytearray(512)
        struct.pack_into('<8sIIIIQQQQ16sQIII', header, 0, b'EFI PART', 0x10000, 92, 0, 0,
                         current, other, 34, size-34, uuid.UUID(int=1).bytes_le,
                         table, 128, 128, zlib.crc32(entries))
        struct.pack_into('<I', header, 16, zlib.crc32(header[:92]))
        data[current*512:(current+1)*512] = header
        data[table*512:table*512+len(entries)] = entries
    data[first*512:(first+count)*512] = volume.read_bytes()
    disk = work / 'disk.img'
    disk.write_bytes(data)
    return disk, volume, first*512, count*512, data


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--partuuid', required=True)
    parser.add_argument('--fsuuid', required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--vendor', choices=('amd', 'intel'), default='intel')
    parser.add_argument('--root', action='store_true')
    parser.add_argument('--filesystem', choices=root_image.FILESYSTEM_FEATURES, default='ext2')
    parser.add_argument('--interrupt', action='store_true',
                        help='Cut power after sync on the first installed ext4 boot')
    parser.add_argument('--refuse', action='store_true', help='expect UUID mismatch; no disk changes')
    uefi.arguments(parser)
    args = parser.parse_args()
    if args.interrupt and (not args.root or args.refuse or args.filesystem != 'ext4'):
        parser.error('--interrupt requires an installed ext4 root')
    for value in (args.partuuid, args.fsuuid):
        if len(value) != 32 or len(bytes.fromhex(value)) != 16:
            parser.error('identities must be 32 hex digits')
    args.output.mkdir(parents=True, exist_ok=True)
    # Keep the test disk under the build profile. QEMU Unix sockets
    # use a short private name even in a deeply nested checkout.
    with tempfile.TemporaryDirectory(prefix='disk-', dir=args.output) as directory, \
            tempfile.TemporaryDirectory(prefix='tunix-persist-') as sockets:
        work = Path(directory)
        partuuid = (("0" if args.partuuid[0] != "0" else "1") + args.partuuid[1:]) if args.refuse else args.partuuid
        programs = args.disk.parent.parent / 'userspace' if args.root else None
        data, volume, begin, count, original = fixture(work, partuuid, args.fsuuid,
                                                       args.filesystem, programs)
        for boot in range(1 if args.refuse else 2):
            qmp, qtest = Path(sockets) / 'qmp', Path(sockets) / 'qtest'
            serial = (args.output / f'boot{boot}.serial').resolve()
            serial.unlink(missing_ok=True)
            command = [str(LOCAL_QEMU), '-machine', 'q35,kernel-irqchip=split', '-accel', 'kvm',
                       *native_wait_args('host,migratable=off', native_wait_profile()),
                       '-smp', '2', '-m', str(GUEST_MEMORY_MIB),
                       '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0,snapshot=on',
                       '-drive', f'file={data},format=raw,if=none,id=data,cache=writeback',
                       '-device', 'pcie-root-port,id=storageport,bus=pcie.0,addr=5,chassis=5',
                       '-device', 'nvme,id=storage,bus=storageport,addr=0,serial=TUNIXTEST,max_ioqpairs=4,msix_qsize=5',
                       '-device', 'nvme-ns,bus=storage,drive=data,nsid=1,shared=off',
                       '-device', ('intel-iommu,intremap=on' if args.vendor == 'intel' else
                                   'amd-iommu,dma-remap=on,intremap=on,xtsup=on,device-iotlb=off'),
                       '-fw_cfg', 'name=opt/tunix/iommu,string=q35-isolated-v1',
                       '-boot', 'c', '-display', 'none', '-monitor', 'none', '-nic', 'none',
                       '-serial', f'file:{serial}', '-qmp', f'unix:{qmp},server=on,wait=off',
                       '-qtest', f'unix:{qtest},server=on,wait=off', '-qtest-log', '/dev/null',
                       '-S', '-no-reboot', *uefi.flags(args, work)]
            (args.output / f'boot{boot}.command.json').write_text(json.dumps(command, indent=2))
            with (args.output / f'boot{boot}.stderr').open('w') as errors:
                proc = subprocess.Popen(command, stdout=errors, stderr=errors)
                control = None
                try:
                    pci_group_fixture.configure(qtest, True, ports=(5,))
                    control = Qmp(qmp, proc)
                    control.command('cont')
                    def text():
                        return SGR.sub(b'', serial.read_bytes()).decode(errors='replace') if serial.exists() else ''
                    def wait(marker):
                        deadline = time.monotonic() + 120
                        while time.monotonic() < deadline:
                            log = text()
                            if marker in log:
                                return
                            if ('[panic]' in log or 'init: invalid login policy' in log or
                                    proc.poll() is not None):
                                raise RuntimeError(f'guest stopped before {marker}; see {serial}')
                            time.sleep(.1)
                        raise RuntimeError(f'timeout waiting for {marker}; see {serial}')
                    if args.refuse:
                        wait('identity, mount or write-window refused')
                    else:
                        wait('tunix$ ')
                        if args.interrupt and boot and 'preview=1' not in text():
                            raise RuntimeError('guarded root did not admit private journal recovery')
                        marker = (f'{args.filesystem} root active;' if args.root
                                  else f'verified {args.filesystem} at /mnt')
                        if marker not in text():
                            raise RuntimeError('mount proof missing')
                        keyboard = Keyboard(qmp, command=control.command)

                        def type_line(line):
                            if args.root:
                                line = line.replace('/mnt/', '/tmp/')
                            keyboard.type_text(line + '\n')

                        if boot == 0:
                            type_line('echo nvme-persistent-a > /mnt/proof')
                            type_line('cp /bin/sh /mnt/sh')
                        else:
                            type_line('grep -q nvme-persistent-a /mnt/proof && echo verified-persistence')
                            wait('\nverified-persistence\r\n')
                            type_line('/mnt/sh -c true && echo disk-exec-pass')
                            wait('\ndisk-exec-pass\r\n')
                            type_line('echo nvme-persistent-b >> /mnt/proof')
                        if args.interrupt and not boot:
                            type_line('/bin/root-demo --sync / && echo before-cut')
                            wait('\nbefore-cut\r\n')
                            # Stop before unmounting. The next guest must recover the
                            # exact crash state, including any uncheckpointed log.
                            control.command('quit')
                        else:
                            type_line('reboot')
                        proc.wait(timeout=60)
                        if not (args.interrupt and not boot):
                            if ('filesystems frozen and clean; ACPI ' not in text()
                                    or 'normal shutdown complete; backing retained' not in text()):
                                raise RuntimeError('missing clean filesystem/controller shutdown')
                finally:
                    if control:
                        control.close()
                    if proc.poll() is None:
                        proc.terminate()
                        proc.wait(timeout=10)
            contents = data.read_bytes()
            if args.refuse:
                assert contents == original, 'refused identity modified disk'
                print('PASS: identity mismatch refused without disk changes')
                return
            assert contents[:begin] == original[:begin] and contents[begin+count:] == original[begin+count:]
            if args.interrupt and not boot:
                assert root_image.volume_state(data, begin) == ('ext4', False)
                continue
            volume.write_bytes(contents[begin:begin+count])
            checked = subprocess.run(['e2fsck', '-fn', str(volume)], capture_output=True)
            (args.output / f'boot{boot}.fsck').write_bytes(checked.stdout + checked.stderr)
            assert checked.returncode == 0
            proof = subprocess.run(['debugfs', '-R', 'cat /tmp/proof' if args.root else 'cat /proof', str(volume)], check=True, capture_output=True).stdout
            assert proof == b'nvme-persistent-a\n' + (b'nvme-persistent-b\n' if boot else b'')
            program = subprocess.run(['debugfs', '-R', 'cat /tmp/sh' if args.root else 'cat /sh', str(volume)], check=True, capture_output=True).stdout
            assert program == (args.disk.parent.parent / 'userspace/busybox.elf').read_bytes()
        (args.output / 'result.json').write_text(json.dumps({'passed': True, 'boots': 2,
            'format': args.filesystem, 'interrupted': args.interrupt,
            'outside_partition_unchanged': True, 'payload_sha256': hashlib.sha256(args.disk.read_bytes()).hexdigest()}, indent=2))
        mode = 'interrupted' if args.interrupt else 'clean'
        print(f'PASS: {args.filesystem} NVMe persistence ({mode}), offline fsck and write bounds')


if __name__ == '__main__':
    main()
