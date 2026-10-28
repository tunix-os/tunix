#!/usr/bin/env python3
"""Interrupted writable root, embedded recovery, offline repair and second boot."""
import argparse
from pathlib import Path
import shutil
import subprocess
import sys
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
      '--vendor',args.vendor,'--nic','--ovmf-code',str(args.ovmf_code),'--ovmf-vars',str(args.ovmf_vars)]
if args.uefi: base+=['--uefi']
subprocess.run(base+['--profile','root','--output',str(args.output/'first')],check=True)
label=('uefi' if args.uefi else 'bios')+'-'+args.vendor+'-root-nic'
source=args.output/'first'/(label+'.data.img')
subprocess.run(base+['--profile','root-recovery','--root-source',str(source),
                    '--output',str(args.output/'recovery')],check=True)
repaired=args.output/'repaired.img'
shutil.copyfile(source,repaired)
root_image.check(repaired,True)
subprocess.run(base+['--profile','root','--root-source',str(repaired),'--root-count','2',
                    '--output',str(args.output/'second')],check=True)
print('PASS: dirty root refusal, unchanged recovery disk, offline repair and reboot persistence')
