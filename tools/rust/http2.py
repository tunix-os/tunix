#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2027 Tunix contributors
"""Fetch and execute a crate from a disposable HTTP/2-only sparse registry."""
import argparse
import hashlib
import io
import json
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
import https_fixture
import root_image
from toolchain_guest_config import bootstrap_memory_mib, default_jobs


def registry(root):
    name = 'tunix-example'
    vers = '0.1.0'
    crate = root / 'example.crate'
    with tarfile.open(crate, 'w:gz') as archive:
        for filename, text in (
            ('Cargo.toml', f'[package]\nname="{name}"\nversion="{vers}"\nedition="2021"\n'),
            ('src/lib.rs', 'pub fn answer() -> u32 { 42 }\n'),
        ):
            entry = tarfile.TarInfo(f'{name}-{vers}/{filename}')
            entry.size = len(text)
            archive.addfile(entry, io.BytesIO(text.encode()))
    index = dict(name=name, vers=vers, deps=[], features={}, yanked=False,
                 cksum=hashlib.sha256(crate.read_bytes()).hexdigest())
    (root / 'index.json').write_text(json.dumps(index) + '\n')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('vm', type=Path)
    parser.add_argument('overlay', type=Path)
    parser.add_argument('--jobs', type=int, default=default_jobs())
    parser.add_argument('--vendor', choices=['amd', 'intel'], default='amd')
    parser.add_argument('--uefi', action='store_true')
    args = parser.parse_args()
    vm = args.vm.resolve()
    with tempfile.TemporaryDirectory(dir=vm) as tmp:
        root = Path(tmp)
        disk, script, runner = root / 'root.img', root / 'build.sh', root / 'runner'
        registry(root)
        cert, _ = https_fixture.certificate(root)
        subprocess.run([vm / 'sdk/bin/x86_64-unknown-tunix-cc', '-O2',
                        'tests/toolchain/build-user.c', '-o', runner], check=True)
        with https_fixture.http2_server(root, registry=True) as port:
            script.write_text(Path('tests/rust/http2.sh').read_text().replace('@PORT@', str(port)))
            root_image.create(disk, vm / 'userspace', 'busybox', login='autologin', network='user',
                              packages=args.overlay, workload_mb=384,
                              fixture_files=[(runner, 'usr/bin/native-build', 0o755),
                                             (script, 'usr/share/native-build.sh', 0o644),
                                             (cert, 'etc/ssl/test-peer.pem', 0o644)])
            subprocess.run([sys.executable, '-B', 'tools/ahci_test.py', '--profile', 'root',
                            '--shell', '--shell-kind', 'busybox', '--one-disk', '--sdk-smoke',
                            '--nic', '--httpget-nic', 'virtio', '--native-product', 'cargo-http2',
                            '--build-cpus', str(args.jobs), '--memory-mib', str(bootstrap_memory_mib(args.jobs)),
                            '--vendor', args.vendor, '--root-source', disk, '--executables', vm / 'userspace',
                            '--disk', vm / 'images' / ('tunix-uefi.img' if args.uefi else 'tunix.img'),
                            '--output', vm / 'cargo-http2', *(['--uefi'] if args.uefi else [])], check=True)


if __name__ == '__main__':
    main()
