#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise native filesystem utilities on disposable regular files and NVMe namespaces."""
from qemu_platform import GUEST_MEMORY_MIB, native_wait_args, native_wait_profile
import argparse
import binascii
import json
from pathlib import Path
import re
import secrets
import struct
import subprocess
import tarfile
import tempfile
import time

from iommu_test import qmp_commands
from port_sources import fetch_file
from smoke import LOCAL_QEMU, SGR
from terminal_fixture import Keyboard, has_shell_prompt
import pci_group_fixture
import root_image
import uefi


def dosfstools_tests(build, work):
    """Provide upstream scripts and golden images without installing them in demo."""
    src = json.loads(Path('ports/dosfstools/package.json').read_text())['source']
    archive = build / 'distfiles' / (src['sha256'] + '.tar')
    fetch_file(src['url'], archive, src['sha256'])
    out = work / 'dosfstools-tests.tar'
    with tarfile.open(archive) as release, tarfile.open(out, 'w') as suite:
        for entry in release.getmembers():
            parts = Path(entry.name).parts
            if len(parts) == 3 and parts[1] == 'tests' and entry.isfile():
                data = release.extractfile(entry)
                entry.name = 'tests/' + parts[2]
                suite.addfile(entry, data)
    return out


def boot(args, work, serial, volumes, command, marker, boot_image=None, *, power_cut=False):
    """Start each guest with private OVMF variables and supplied volumes only."""
    qmp, qtest = work / 'qmp', work / 'qtest'
    qmp.unlink(missing_ok=True)
    qtest.unlink(missing_ok=True)
    log = ['-serial', 'file:' + str(serial), '-display', 'none', '-monitor', 'none']
    devices = ['-device', 'pcie-root-port,id=storageport,bus=pcie.0,addr=5,chassis=5,hotplug=off',
               '-device', 'nvme,id=storage,bus=storageport,addr=0,serial=TUNIXFS,max_ioqpairs=4,msix_qsize=5',
               '-fw_cfg', 'name=opt/tunix/iommu,string=q35-isolated-v1',
               '-device', 'amd-iommu,id=vi,dma-remap=on,intremap=on,xtsup=on,device-iotlb=off']
    if boot_image is not None:
        devices += ['-drive', f'file={boot_image},format=raw,if=ide,index=0,snapshot=on']
    for i, (volume, sector) in enumerate(volumes):
        devices += ['-drive', f'file={volume},format=raw,if=none,id=data{i},cache=writeback',
                    '-device', f'nvme-ns,drive=data{i},bus=storage,nsid={i + 1},shared=off,'
                               f'logical_block_size={sector},physical_block_size=4096']
    argv = [str(LOCAL_QEMU), '-machine', 'q35,kernel-irqchip=split', '-accel', 'kvm',
            *native_wait_args('host,migratable=off', native_wait_profile()), '-smp', '4', '-m', str(GUEST_MEMORY_MIB), '-nic', 'none', '-no-reboot',
            '-S', '-qmp', f'unix:{qmp},server=on,wait=off', '-qtest', f'unix:{qtest},server=on,wait=off',
            '-qtest-log', '/dev/null', *log, *devices, *uefi.flags(args, work)]
    def read():
        return SGR.sub(b'', serial.read_bytes()).decode(errors='replace') if serial.exists() else ''
    with serial.with_suffix('.stderr').open('wb') as errors, subprocess.Popen(argv, stderr=errors) as vm:
        try:
            pci_group_fixture.configure(qtest, True, ports=(5,))
            qmp_commands(qmp, [('cont', {})])
            end = time.monotonic() + 120
            while not has_shell_prompt(read()):
                if vm.poll() is not None or time.monotonic() >= end or '[panic]' in read():
                    raise RuntimeError('guest boot failed; see ' + str(serial))
                time.sleep(.15)
            if f'{args.root_fs} root active;' not in read():
                raise RuntimeError('guest did not mount the disk root')
            initial = serial.stat().st_size
            keyboard = Keyboard(qmp)
            keyboard.type_text(command + '; echo fixture-status=$?\n')
            end = time.monotonic() + 1200
            while time.monotonic() < end:
                with serial.open('rb') as log:
                    log.seek(initial)
                    result = SGR.sub(b'', log.read()).decode(errors='replace')
                status = re.search(r'^fixture-status=(\d+)\r?$', result, re.MULTILINE)
                if status and has_shell_prompt(result[status.end():]):
                    if status[1] != '0' or marker not in result.splitlines():
                        raise RuntimeError('guest command failed; see ' + str(serial))
                    break
                if vm.poll() is not None or '[panic]' in result:
                    raise RuntimeError('guest stopped; see ' + str(serial))
                time.sleep(.25)
            else:
                raise RuntimeError('guest command timed out; see ' + str(serial))
            if power_cut:
                vm.kill()
                vm.wait(timeout=10)
                return
            keyboard.type_text('/bin/shutdown\n')
            if vm.wait(timeout=45):
                raise RuntimeError('guest shutdown failed')
        finally:
            if vm.poll() is None:
                vm.terminate()
                vm.wait(timeout=10)


def extract_partition(disk, sector, part, target):
    with disk.open('rb') as src, target.open('wb') as dst:
        sectors = disk.stat().st_size // sector
        def table(at, other):
            src.seek(at * sector)
            header = bytearray(src.read(sector))
            if header[:8] != b'EFI PART':
                raise ValueError('missing GPT header')
            size, crc = struct.unpack_from('<II', header, 12)
            struct.pack_into('<I', header, 16, 0)
            if (not 92 <= size <= sector or binascii.crc32(header[:size]) != crc or
                    struct.unpack_from('<QQ', header, 24) != (at, other)):
                raise ValueError('invalid GPT header or backup location')
            lba, entries, stride, crc = struct.unpack_from('<QIII', header, 72)
            if not 1 <= part <= entries <= 128 or stride != 128:
                raise ValueError('invalid partition table')
            src.seek(lba * sector)
            rows = src.read(entries * stride)
            if len(rows) != entries * stride or binascii.crc32(rows) != crc:
                raise ValueError('invalid GPT table checksum')
            return header[40:72], rows

        geometry, rows = table(1, sectors - 1)
        if (geometry, rows) != table(sectors - 1, 1):
            raise ValueError('GPT copies disagree')
        first, last = struct.unpack_from('<QQ', rows, (part - 1) * 128 + 32)
        if not 0 < first <= last < disk.stat().st_size // sector:
            raise ValueError('invalid test partition')
        src.seek(first * sector)
        left = (last - first + 1) * sector
        while left:
            chunk = src.read(min(left, 1 << 20))
            if not chunk:
                raise ValueError('short partition')
            dst.write(chunk)
            left -= len(chunk)


def check_fat(part, sector):
    with part.open('rb') as volume:
        volume.seek(11)
        if int.from_bytes(volume.read(2), 'little') != sector:
            raise RuntimeError('FAT BPB sector size disagrees with namespace')
    subprocess.run(['fsck.fat', '-n', part], check=True)
    data = subprocess.check_output(['mtype', '-i', part, '::/proof.txt'])
    if data != f'guest FAT {sector}\n'.encode():
        raise RuntimeError('FAT proof file changed')


def check_extended(part, sector, filesystem, stress):
    subprocess.run(['e2fsck', '-fn', part], check=True)
    data = subprocess.check_output(['debugfs', '-R', 'cat /proof.txt', part])
    acl = subprocess.check_output(['debugfs', '-R', 'ea_list /proof.txt', part])
    indexed = subprocess.check_output(['debugfs', '-R', 'stat /index', part], text=True)
    flags = re.search(r'Flags: 0x([a-fA-F0-9]+)', indexed)
    if not flags or not (int(flags[1], 16) & 0x1000):
        raise RuntimeError('indexed directory flag missing after e2fsck -D')
    if data != f'guest {filesystem} {sector}\n'.encode() or b'system.posix_acl_access' not in acl:
        raise RuntimeError(f'{filesystem} data or named ACL missing')
    if filesystem == 'ext4':
        for index, mode in enumerate(('journal', 'writeback', 'ordered'), start=1):
            # Both systems run the same unprivileged syscall workload. Compare
            # stopped guest media independently of its page cache and checker.
            reference = part.parent / f'expected-{mode}-{sector}'
            subprocess.run([stress, reference, str(sector + index), '2048'], check=True)
            data = subprocess.check_output(['debugfs', '-R', f'cat /stress-{mode}', part])
            if data != reference.read_bytes():
                raise RuntimeError(f'ext4 data={mode} mixed syscall data differs from Linux')
            data = subprocess.check_output(['debugfs', '-R', f'cat /index/{mode}', part])
            if data != bytes(4 << 20) + f'{mode}\n'.encode():
                raise RuntimeError(f'ext4 data={mode} did not persist exact data')


def check_install(args, work, vm, scratch, sector, part, token):
    subprocess.run(['e2fsck', '-fn', part], check=True)
    # Both configuration files must identify the destination after its disk number changes.
    root_uuid = subprocess.check_output(['blkid', '-p', '-s', 'UUID', '-o', 'value', part], text=True).strip()
    selector = 'UUID=' + root_uuid
    grub = subprocess.check_output(['debugfs', '-R', 'cat /boot/grub/grub.cfg', part], text=True)
    table = subprocess.check_output(['debugfs', '-R', 'cat /etc/fstab', part], text=True)
    if not root_uuid or not any(line.split() == ['multiboot2', '/boot/tunix.elf', 'root=' + selector]
                                for line in grub.splitlines()):
        raise RuntimeError('installed GRUB entry does not select the destination filesystem UUID')
    if not any(line.split()[:3] == [selector, '/', args.root_fs] for line in table.splitlines()):
        raise RuntimeError('installed root fstab does not select the destination filesystem UUID')
    extract_partition(scratch, sector, 2, part)
    subprocess.run(['fsck.fat', '-n', part], check=True)
    subprocess.run(['mdir', '-i', part, '::/EFI/BOOT/BOOTX64.EFI'], check=True)
    # Remove the source namespace and bootstrap IDE disk. Fresh OVMF variables
    # force firmware to find the removable boot path on the installation itself.
    # Run one entry point from each port using the installed loader and DSOs.
    # Only the newly populated root contains this boot's random token.
    boot(args, work, vm / 'installed-only.serial', [(scratch, sector)],
         'export PATH=/usr/sbin:/usr/bin:/sbin:/bin; '
         'cmake --version && ctest --version && htop --version && fatlabel --version && '
         'e2fsck -V && grub-install --version && cat /etc/installed-wave9', token)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('stage', choices=['fat', 'ext2', 'ext4', 'install'])
    parser.add_argument('--install-fs', choices=root_image.FILESYSTEM_FEATURES,
                        default=root_image.DEFAULT_FILESYSTEM)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--overlay', type=Path, required=True)
    uefi.arguments(parser)
    args = parser.parse_args()
    build = args.build_dir.resolve()
    install = args.stage == 'install'
    args.root_fs = args.install_fs if install else ('ext4' if args.stage == 'ext4' else 'ext2')
    vm = build / ('fs-install-vm' if install else 'fs-ports-vm')
    subprocess.run(['make', 'disk-uefi', 'root-programs', f'BUILD_DIR={vm}', 'ROOT_DISK=1',
                    'ROOT_TRANSPORT=nvme', 'BUSYBOX=1', 'BASH=0', 'SELF_TESTS=0', 'SCHED_DEBUG=0',
                    *(['LTO_DEFAULT=1'] if install else [])],
                   check=True, close_fds=False)
    args.uefi = True
    with tempfile.TemporaryDirectory(prefix='fs-ports-', dir=vm) as temporary:
        work = Path(temporary)
        fixtures = [(f'tests/fs-ports/{args.stage}.sh', 'usr/bin/fs-port-test')]
        if args.stage == 'ext4':
            for exe in ('extent-stress', 'namespace-stress'):
                fixtures.append((build / 'fs-port-tests' / exe, 'usr/bin/' + exe, 0o755))
        if args.stage == 'fat':
            fixtures.append((dosfstools_tests(build, work), 'usr/share/dosfstools-tests.tar'))
        if args.stage == 'install':
            fixtures.append((vm / 'kernel/tunix.elf', 'usr/share/install-tunix.elf'))
            fixtures.append(('tests/toolchain/cmake-process.cmake', 'usr/share/cmake-process-test.cmake'))
        source = work / 'source.img'
        root_image.create(source, vm / 'userspace', shell='busybox', packages=args.overlay,
                          login='autologin', fixture_files=fixtures, size_mb=3072 if install else 1536,
                          filesystem=args.root_fs, workload_mb=256 if install else 0)
        # Carry the source builder's inode and payload estimate through both
        # guest partitioning and target capacity. Leave space for the ESP,
        # GPT copies and alignment outside the root partition.
        install_mib = (source.stat().st_size - root_image.FIRST) // root_image.MIB
        markers = {'fat': 'Native FAT utilities passed', 'ext2': 'Native ext2 utilities passed',
                   'ext4': 'Native ext4 utilities passed',
                   'install': 'Native GRUB installation passed'}
        for sector in ((512,) if args.stage == 'install' else (512, 4096)):
            scratch = work / 'target.img'
            with scratch.open('wb') as out:
                out.truncate(((install_mib + 384) if install else 384) * root_image.MIB)
            # Keep the input root pristine across independent sector-size runs.
            root = work / 'test-root.img'
            subprocess.run(['cp', '--reflink=auto', '--sparse=always', source, root], check=True)
            if args.stage == 'ext4':
                boot(args, work, vm / f'ext4-{sector}-prepare.serial', [(root, 512), (scratch, sector)],
                     f'sh /usr/bin/fs-port-test {sector} prepare', 'Ready for unclean shutdown',
                     vm / 'images/tunix-uefi.img', power_cut=True)
                subprocess.run(['cp', '--reflink=auto', '--sparse=always', source, root], check=True)
            token = secrets.token_hex(12)
            argument = f'{token} {args.root_fs} {install_mib}' if install else str(sector)
            boot(args, work, vm / f'{args.stage}-{sector}.serial', [(root, 512), (scratch, sector)],
                 f'sh /usr/bin/fs-port-test {argument}', markers[args.stage], vm / 'images/tunix-uefi.img')
            part = work / 'partition.img'
            extract_partition(scratch, sector, 1, part)
            if args.stage == 'install':
                check_install(args, work, vm, scratch, sector, part, token)
            elif args.stage in ('ext2', 'ext4'):
                check_extended(part, sector, args.stage, build / 'fs-port-tests/extent-stress-host')
            else:
                check_fat(part, sector)
            print(f'PASS: {args.stage} native tools and host verification ({sector}-byte sectors)')


if __name__ == '__main__':
    main()
