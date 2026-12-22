#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
program=Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory(prefix="tunix-cpu-blk-usb-") as directory:
    for name in ('lscpu','lspci','lsblk','lsusb'):
        link=Path(directory)/name
        link.symlink_to(program)
        result=subprocess.run([str(link),'--json'],check=True,capture_output=True,text=True)
        value=json.loads(result.stdout)
        assert value['status']=='complete' and value['total']==2 and len(value['records'])==2
        if name=='lscpu':
            assert [r['cpu'] for r in value['records']]==[0,1]
            assert value['records'][0]['vendor']=='bad???'
            assert len(value['records'][0]['brand']) == 48 and value['records'][0]['brand'][3] == '?'
            assert value['records'][0]['features'] == 20
        elif name=='lsusb':
            assert value['scope']=='managed-xhci' and value['records'][0]['speed_kbps']==1500
        elif name=='lsblk':
            assert [r['name'] for r in value['records']]==['disk0','disk1']
            assert value['records'][0]['sector_bytes']==512
            assert value['records'][0]['partitions_known']
            assert value['records'][0]['partitions'][0]['filesystem']==1
            assert value['records'][0]['partitions'][0]['flags']==7
        else:
            assert value['records'][0]['capabilities']==10
            assert value['records'][0]['parent'] is None
            assert [r['segment'] for r in value['records']]==[0,1]
            assert value['records'][0]['vendor']==0x1234
        output=subprocess.run([str(link)],check=True,capture_output=True,text=True).stdout
        if name == 'lspci':
            ids = Path(directory) / 'pci.ids'
            ids.write_text('1234  Test Vendor\n\tabcd  Test Device\nC 01  Storage\n\t06  SATA\n')
            formatted = subprocess.run([str(link), '-nn', '-i', str(ids), '-s', '0001:04:05.1',
                                        '-d', '1234:abcd:0106'], check=True,
                                       capture_output=True, text=True).stdout
            assert formatted == '0001:04:05.1 SATA [0106]: Test Vendor Test Device [1234:abcd] (rev 02)\n'
            numeric = subprocess.run([str(link), '-n'], check=True, capture_output=True, text=True).stdout
            assert len(numeric.splitlines()) == 2 and '0000:04:05.1 0106: 1234:abcd' in numeric
        else:
            assert 'complete, 2 records' in output
        assert subprocess.run([str(link),'--invalid'],capture_output=True).returncode==2
        partial=subprocess.run([str(link),'--json'],env=dict(os.environ,HW_TEST_MODE='partial'),capture_output=True,text=True)
        assert partial.returncode==1 and json.loads(partial.stdout)['status']=='partial'
        denied=subprocess.run([str(link),'--json'],env=dict(os.environ,HW_TEST_MODE='fail'),capture_output=True,text=True)
        assert denied.returncode==1 and not denied.stdout
        if name in ('lsusb','lsblk'):
            large = subprocess.run([str(link), '--json'], check=True, capture_output=True,
                                   text=True, env=dict(os.environ, HW_TEST_MODE='large'))
            records = json.loads(large.stdout)['records']
            assert len(records) == 65
            if name == 'lsblk':
                assert sum(len(d['partitions']) for d in records) == 2050
                assert records[-1]['partitions'][-1]['number'] == 2
            retry=subprocess.run([str(link),'--json'],env=dict(os.environ,HW_TEST_MODE='retry'),capture_output=True,text=True)
            assert retry.returncode==0 and len(json.loads(retry.stdout)['records'])==2
            churn=subprocess.run([str(link),'--json'],env=dict(os.environ,HW_TEST_MODE='churn'),capture_output=True,text=True)
            assert churn.returncode==1 and not churn.stdout and 'changed repeatedly' in churn.stderr
        if name=='lsblk':
            unknown=subprocess.run([str(link),'--json'],env=dict(os.environ,HW_TEST_MODE='unknown'),capture_output=True,text=True,check=True)
            assert all(not r['partitions_known'] and not r['partitions'] for r in json.loads(unknown.stdout)['records'])
print('PASS: native inventory command pagination, JSON, text sanitization and options')
