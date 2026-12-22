#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Reboot interrupted ext4 roots through the embedded Tunix checker."""
import argparse
from pathlib import Path
import subprocess
import sys
import struct
import tempfile
import root_image
import uefi


def retire_pair(out, label):
    """Remove only this successful root run's crash image and replay copy."""
    for suffix in ('.data.img', '.ext4.raw'):
        (out / (label + suffix)).unlink()


def policy_recovery(args, base, label):
    """Use committed policy in preference to stale/damaged home blocks."""
    with tempfile.TemporaryDirectory(dir=args.output) as tmp:
        work = Path(tmp)
        root = work / 'root'
        raw = work / 'volume'
        trace = work / 'writes'
        root_image.create(root, args.executables, 'keytest', login='autologin', filesystem='ext4')
        with root.open('rb') as disk, raw.open('wb') as volume:
            root_image.copy_sparse(disk, volume, root_image.FIRST, 0)
        # A valid old root must not authorize writes if the log points elsewhere.
        # Conversely a valid committed table must override damaged home data.
        for mode in ('mismatch', 'policy'):
            out = args.output / mode
            image = work / mode
            subprocess.run(['cp', '--sparse=always', '--reflink=auto', root, image], check=True)
            subprocess.run([args.test, raw, mode, trace], check=True)
            with image.open('r+b') as disk, trace.open('rb') as writes:
                if mode == 'policy':
                    home = subprocess.check_output(['debugfs', '-R', 'bmap /etc/fstab 0', raw])
                    disk.seek(root_image.FIRST + int(home) * 4096)
                    disk.write(b'broken policy\0')
                committed = False
                while header := writes.read(16):
                    at, n = struct.unpack('<QQ', header)
                    if not n:
                        if committed:
                            break
                        continue
                    data = writes.read(n)
                    assert len(data) == n
                    disk.seek(root_image.FIRST + at)
                    disk.write(data)
                    if data.startswith(bytes.fromhex('c03b399800000002')):
                        committed = True
                assert committed
            cmd = base.copy()
            case = label
            if mode == 'mismatch':
                cmd[cmd.index('--profile') + 1] = 'root-recovery'
                case = case.replace('-root-nic', '-root-recovery-nic')
            subprocess.run(cmd + ['--root-source', image, '--output', out], check=True)
            log = (out / (case + '.serial')).read_text(errors='replace')
            assert 'fsck: previewing ext4 journal on private pages' in log
            if mode == 'mismatch':
                assert 'fsck: pass 1 checking' not in log and 'using embedded recovery' in log
            else:
                assert 'fsck: pass 1 checking disk0p1' in log and 'root: ext4 root active;' in log
                if not args.keep_images:
                    retire_pair(out, case)
            print(f'PASS: ext4 {mode} fixture, offline policy preview before write admission')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--test', type=Path, required=True)
    parser.add_argument('--policy-only', action='store_true')
    parser.add_argument('--keep-images', action='store_true')
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--executables', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--vendor', choices=('amd', 'intel'), default='amd')
    uefi.arguments(parser)
    args = parser.parse_args()
    base = [sys.executable, 'tools/ahci_test.py', '--disk', str(args.disk),
            '--executables', str(args.executables), '--vendor', args.vendor, '--nic',
            '--ovmf-code', str(args.ovmf_code), '--ovmf-vars', str(args.ovmf_vars),
            '--profile', 'root', '--root-fs', 'ext4']
    if args.uefi:
        base += ['--uefi']
    label = ('uefi' if args.uefi else 'bios') + '-' + args.vendor + '-root-nic'
    args.output.mkdir(parents=True, exist_ok=True)
    policy_recovery(args, base, label)
    if args.policy_only:
        return
    for mode, check in (('ordered,fast_commit', 1), ('journal', 0), ('writeback,fast_commit', 1)):
        directory = args.output / mode.split(',')[0]
        options = ['--root-options', 'rw,data=' + mode, '--root-pass', str(check)]
        # Stop QEMU after the guest fsyncs the file and parent, cutting power
        # without a clean unmount. Require each boot to observe all prior appends.
        for boot in (1, 2):
            out = directory / str(boot)
            source = directory / '1' / (label + '.data.img')
            subprocess.run(base + options + ['--output', str(out), '--root-count', str(boot)] +
                           (['--root-source', str(source)] if boot > 1 else []), check=True)
            log = (out / (label + '.serial')).read_text(errors='replace')
            assert 'root: ext4 root active;' in log
            assert ('fsck: pass 1 checking' in log) == bool(check)
            if boot > 1:
                assert 'fsck: previewing ext4 journal on private pages' in log
                assert log.count('recovering journal') == 2
                assert ('fsck: replaying ext4 journal' in log) == (check == 0)
        if not args.keep_images:
            # Preserve the first boot until the replay assertions also passed.
            for boot in (1, 2):
                retire_pair(directory / str(boot), label)
        print(f'PASS: ext4 data={mode} pass={check} boot, recovery and persistence')


if __name__ == '__main__':
    main()
