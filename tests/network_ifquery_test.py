# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise the production command against persistent configuration."""
import json
from pathlib import Path
import subprocess
import sys
import tempfile


with tempfile.TemporaryDirectory(prefix='tunix-ifquery-') as directory:
    path = Path(directory) / 'interfaces'
    path.write_text('auto lo eth0\niface lo inet loopback\n'
                    'iface eth0 inet static\naddress 10.0.0.1/24\n'
                    'address 192.168.1.1/24\ngateway 192.168.1.2\n'
                    'iface eth1 inet static\naddress 10.1.0.1/24\n')

    def run(*args, success=True):
        result = subprocess.run([sys.argv[1], '--interfaces', str(path), *args],
                                capture_output=True, text=True)
        assert (result.returncode == 0) == success, result
        return result

    document = json.loads(run('--json').stdout)
    assert document['source'] == 'persistent'
    assert len(document['interfaces']) == 3
    interface = document['interfaces'][1]
    assert interface == dict(name='eth0', family='inet', auto=True, method='static',
                             addresses=['10.0.0.1/24', '192.168.1.1/24'],
                             gateway='192.168.1.2')
    assert run('--list', '--auto').stdout == 'lo\neth0\n'
    assert len(json.loads(run('--json', 'eth1').stdout)['interfaces']) == 1
    normalized = run().stdout
    path.write_text(normalized)
    assert json.loads(run('--json').stdout) == document
    path.write_text(normalized + 'iface eth0 inet6 static\n address 2001:db8::1/64\n gateway fe80::2\n')
    dual = json.loads(run('--json').stdout)
    assert dual['interfaces'][-1]['family'] == 'inet6'
    assert dual['interfaces'][-1]['addresses'] == ['2001:db8::1/64']
    path.write_text(run().stdout)
    assert json.loads(run('--json').stdout) == dual
    path.write_text(normalized)
    assert not run('missing', success=False).stdout
    run('--json', '--list', success=False)
    # A filtered query still validates the entire input before emitting bytes.
    path.write_text(normalized + 'pre-up /bin/false\n')
    assert not run('--json', 'lo', success=False).stdout
    path.write_bytes(b'#' * 16385)
    assert json.loads(run('--json').stdout)['interfaces'] == []
    path.unlink()
    run(success=False)
print('ifquery: persistent selection, JSON, roundtrip and failure boundaries passed')
