#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Interrupted writable root, embedded recovery, offline repair and second boot."""
import argparse
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import root_image
import uefi

parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument('--disk',type=Path,required=True)
parser.add_argument('--executables',type=Path,required=True)
parser.add_argument('--output',type=Path,required=True)
parser.add_argument('--vendor',choices=('amd','intel'),default='amd')
uefi.arguments(parser)
args=parser.parse_args()
args.output.mkdir(parents=True,exist_ok=True)
base=[sys.executable,'tools/ahci_test.py','--disk',str(args.disk),'--executables',str(args.executables),
      '--vendor',args.vendor,'--nic','--root-fs','ext2','--ovmf-code',str(args.ovmf_code),'--ovmf-vars',str(args.ovmf_vars)]
if args.uefi: base+=['--uefi']
subprocess.run(base+['--profile','root','--output',str(args.output/'first')],check=True)
label=('uefi' if args.uefi else 'bios')+'-'+args.vendor+'-root-nic'
source=args.output/'first'/(label+'.data.img')
# The first VM stopped without unmount. Its pass-1 table requests native preen.
subprocess.run(base+['--profile','root','--root-source',str(source),'--root-count','2',
                    '--output',str(args.output/'second')],check=True)
serial = (args.output/'second'/(label+'.serial')).read_text(errors='replace')
assert 'fsck: pass 1 checking' in serial and 'was not cleanly unmounted' in serial
# A pass-0 root retains normal dirty-volume refusal. Change just its table on
# a disposable copy and require every byte of that disk to survive the refusal.
with tempfile.TemporaryDirectory(dir=args.output) as scratch:
    work = Path(scratch)
    unchecked = work/'no-check.img'
    shutil.copyfile(source, unchecked)
    volume = work/'volume'
    with unchecked.open('rb') as disk, volume.open('wb') as out:
        disk.seek(root_image.FIRST)
        shutil.copyfileobj(disk, out)
    table = work/'fstab'
    original = root_image.command('debugfs','-R','cat /etc/fstab',str(volume)).stdout
    changed = original.replace(b' / ext2 rw 0 1\n', b' / ext2 rw 0 0\n')
    assert changed != original
    # A valid selector for the other attached disk must fail before fsck can
    # write to either volume. The harness checks both complete disk hashes.
    mismatched = b'tunix:disk1p1 / ext2 rw 0 1\n'
    for case, contents in (('recovery', changed), ('wrong-source', mismatched)):
        table.write_bytes(contents)
        for command in ('rm /etc/fstab', f'write {table} /etc/fstab'):
            root_image.command('debugfs', '-w', '-R', command, str(volume))
        with unchecked.open('r+b') as disk, volume.open('rb') as src:
            disk.seek(root_image.FIRST)
            shutil.copyfileobj(src, disk)
        subprocess.run(base+['--profile','root-recovery','--root-source',str(unchecked),
                            '--output',str(args.output/case)],check=True)
        log = next((args.output / case).glob('*.serial')).read_text(errors='replace')
        assert 'fsck: pass' not in log
print('PASS: pass-1 repair and persistence; pass-0 and mismatched root preserve both disks')
