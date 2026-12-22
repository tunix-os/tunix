#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Independent geometry/mirror/FSInfo validation of writable FAT32 fixtures."""
import argparse
from pathlib import Path
import struct
import subprocess
import os
parser=argparse.ArgumentParser(description=__doc__)
parser.add_argument('test',type=Path)
parser.add_argument('output',type=Path)
args=parser.parse_args()
args.output.mkdir(parents=True,exist_ok=True)
for sector,cluster_sectors,size in [(512,1,64),(512,8,512),(4096,1,512)]:
    raw=args.output/f'{sector}-{cluster_sectors}.raw'
    with raw.open('wb') as out: out.truncate(size*1024*1024)
    subprocess.run(['mkfs.fat','-F','32','-S',str(sector),'-s',str(cluster_sectors),str(raw)],check=True)
    for active in (False,True):
        original=bytearray(raw.read_bytes())
        reserved=struct.unpack_from('<H',original,14)[0]
        length=struct.unpack_from('<I',original,36)[0]*sector
        if active:
            original[40]=original[6*sector+40]=0x81
            # Inactive table is deliberately unrelated; mutations must preserve it.
            original[reserved*sector:reserved*sector+length]=b'\xa5'*length
        source=args.output/f'{sector}-{cluster_sectors}-{active}.input'
        result=args.output/f'{sector}-{cluster_sectors}-{active}.output'
        source.write_bytes(original)
        subprocess.run([str(args.test.resolve()),str(source),str(result)],check=True)
        changed=result.read_bytes()
        if active:
            assert changed[reserved*sector:reserved*sector+length]==original[reserved*sector:reserved*sector+length]
            # fsck.fat/mtools do not consistently honor the active-table field.
            # Normalize a COPY for independent checks; original output remains retained.
            check=bytearray(changed)
            check[40]=check[6*sector+40]=0
            check[reserved*sector:reserved*sector+length]=check[reserved*sector+length:reserved*sector+2*length]
            checked=result.with_suffix('.check')
            checked.write_bytes(check)
        else:
            checked=result
            assert changed[reserved*sector:reserved*sector+length]==changed[reserved*sector+length:reserved*sector+2*length]
        subprocess.run(['fsck.fat','-n',str(checked)],check=True)
        result=subprocess.run(['mtype','-i',str(checked),'::/persist.txt'],capture_output=True,check=True,
                              env={**os.environ,'MTOOLS_SKIP_CHECK':'1'})
        assert result.stdout==b'persistent FAT32 bytes\n'
print('PASS: FAT32 mutation with mirrored/active FAT and 512/4096-byte sectors')
