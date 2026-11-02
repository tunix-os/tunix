#!/usr/bin/env python3
import json
from pathlib import Path
import subprocess
import sys
import tempfile
program=Path(sys.argv[1]).resolve()
with tempfile.TemporaryDirectory() as directory:
    for name in ('lscpu','lspci'):
        link=Path(directory)/name
        link.symlink_to(program)
        result=subprocess.run([str(link),'--json'],check=True,capture_output=True,text=True)
        value=json.loads(result.stdout)
        assert value['status']=='complete' and value['total']==2 and len(value['records'])==2
        if name=='lscpu':
            assert [r['cpu'] for r in value['records']]==[0,1]
            assert value['records'][0]['vendor']=='bad???'
        else:
            assert [r['segment'] for r in value['records']]==[0,1]
            assert value['records'][0]['vendor']==0x1234
        output=subprocess.run([str(link)],check=True,capture_output=True,text=True).stdout
        assert 'complete, 2 records' in output
        assert subprocess.run([str(link),'--invalid'],capture_output=True).returncode==2
print('PASS: native inventory command pagination, JSON, text sanitization and options')
