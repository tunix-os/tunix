# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Boot the existing core with an independently endorsed replacement NIC."""
import argparse
import errno
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile

import root_image


def run(build, output):
    output.mkdir(parents=True, exist_ok=True)
    programs = build / 'userspace'
    cli = Path('data/driver-sdk/driverctl').resolve()
    with tempfile.TemporaryDirectory(prefix='driver-', dir=output) as tmp:
        work = Path(tmp)
        overlay = work / 'overlay'
        drivers = overlay / 'usr/libexec/drivers'
        keys = overlay / 'etc/tunix/driver-keys/nic'
        choices = overlay / 'etc/tunix/drivers'
        for directory in (drivers, keys, choices):
            directory.mkdir(parents=True, exist_ok=True)
        for directory in overlay.rglob('*'):
            directory.chmod(0o755)
        name = 'local-e1000e-drv'
        image = drivers / name
        subprocess.run(['strip', '-g', '-o', image, programs / 'e1000e-drv.elf'], check=True)
        assert image.read_bytes() != (programs / 'e1000e-drv.elf').read_bytes()
        image.chmod(0o755)
        subprocess.run([cli, 'keygen', work / 'key'], check=True)
        key = subprocess.check_output(['openssl', 'pkey', '-pubin', '-in', work / 'key/public.pem',
                                      '-pubout', '-outform', 'DER'])
        (keys / (hashlib.sha256(key).hexdigest() + '.der')).write_bytes(key)
        subprocess.run([cli, 'sign', work / 'key/private.pem', image, name, 'nic', '8086:10d3',
                        drivers / (name + '.record')], check=True,
                       env=dict(os.environ, TUNIX_DRIVER_SDK=str(build / 'generated/driver-contract')))
        (choices / '8086:10d3').write_text(name + '\n')
        for path in (keys, choices):
            for f in path.iterdir():
                f.chmod(0o644)
        def boot(label, denied=0):
            root = work / (label + '.img')
            root_image.create(root, programs, 'busybox', packages=overlay, login='autologin',
                              network='user', size_mb=256)
            options = ['--driver-refusal', str(denied)] if denied else ['--httpget', '--httpget-size-mib', '1']
            results = output / label
            subprocess.run([sys.executable, 'tools/ahci_test.py', '--profile', 'root', '--nic',
                            '--shell', '--shell-kind', 'busybox', '--one-disk', *options,
                            '--vendor', 'amd', '--root-source', root, '--executables', programs,
                            '--disk', build / 'images/tunix.img', '--output', results], check=True)
            root.unlink()
            return (results / 'bios-amd-root-nic-shell-one-disk.serial').read_text()

        record = drivers / (name + '.record')
        endorsed = record.read_bytes()
        record.write_bytes(endorsed[:-1] + bytes([endorsed[-1] ^ 1]))
        boot('damaged-signature', 13)
        record.write_bytes(endorsed)
        trusted, = keys.iterdir()
        trusted.unlink()
        boot('untrusted-key', 13)
        trusted.write_bytes(key)
        trusted.chmod(0o644)
        image.write_bytes(image.read_bytes() + b'!')
        boot('modified-image', 13)
        subprocess.run(['strip', '-g', '-o', image, programs / 'e1000e-drv.elf'], check=True)
        image.chmod(0o755)
        catalog = build / 'generated/driver-contract'
        from driver_sdk import generate
        import json
        old_api = json.loads((catalog / 'e1000e.json').read_text())['api']
        for label, api in [('older', old_api+'-previous'), ('newer', old_api+'-next')]:
            alternate = work / label
            generate(alternate, api)
            subprocess.run(['objcopy', '--update-section',
                            f'.note.tunix.driver={alternate / "e1000e.note"}', image], check=True)
            subprocess.run([cli, 'sign', work / 'key/private.pem', image, name, 'nic', '8086:10d3',
                            record], check=True, env=dict(os.environ, TUNIX_DRIVER_SDK=str(alternate)))
            boot(label, 8)
        subprocess.run(['strip', '-g', '-o', image, programs / 'e1000e-drv.elf'], check=True)
        image.chmod(0o755)
        record.write_bytes(endorsed)
        # A specific driverctl override wins over the rule set. Without that
        # override, a rule can select an independently signed image, but the
        # exact same key and digest checks still protect the grant.
        rules = overlay / 'etc/device-rules.d'
        rules.mkdir()
        rules.chmod(0o755)
        policy = rules / '80-local.rules'
        policy.write_text('kind=pci candidate=e1000e-drv driver=off\n')
        policy.chmod(0o644)
        authenticated = 'authenticated disk image /usr/libexec/drivers/' + name
        assert authenticated in boot('local-update')
        (choices / '8086:10d3').unlink()
        boot('disabled', errno.ECANCELED)
        policy.write_text('kind=pci driver=invalid/path\n')
        assert 'rejected rule generation' in boot('invalid-rules', errno.ECANCELED)
        policy.write_text(f'kind=pci vendor=8086 product=10d3 driver={name}\n')
        assert authenticated in boot('selected-by-rule')
        image.write_bytes(image.read_bytes() + b'!')
        boot('modified-rule-image', errno.EACCES)



if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('build', type=Path)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    run(args.build, args.output)
