#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Prepare the ESR vendor directory. Never resolve a different Cargo.lock."""

import hashlib
import json
import subprocess
import sys
import tomllib
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools/rust'))
import bindings  # noqa: E402

# Separate upstream and donor versions. Refuse to carry a fix over to a new
# release until it has been checked against that release's Rust sources.
ADAPT = {
    'errno': ('0.3.14', '0.3.14'),
    'getrandom': ('0.3.3', '0.3.4'),
    'libloading': ('0.8.6', '0.9.0'),
    'mio': ('1.2.4', '1.1.1'),
    'rustix': ('1.1.4', '1.1.3'),
    'socket2': ('0.6.3', '0.6.1'),
    'tokio': ('1.52.3', '1.48.0'),
}


def install_libc(vendor, sysroot):
    txt = bindings.generate(sysroot).replace(
        '#[repr(C)]\npub struct ipv6_mreq {',
        '#[repr(C)]\n#[derive(Copy, Clone)]\npub struct ipv6_mreq {',
    )
    txt += '\n' + Path(__file__).with_name('socket.rs').read_text()
    bindings.install(vendor / 'libc', txt)


def prepare(source, sysroot):
    vendor = source / 'third_party/rust'
    install_libc(vendor, sysroot)
    for name, (version, donor) in ADAPT.items():
        crate = vendor / name
        if tomllib.loads((crate / 'Cargo.toml').read_text())['package']['version'] != version:
            raise ValueError('unreviewed Firefox dependency: ' + name)
        delta = (ROOT / 'ports/rust/patches/crates' / f'{name}-{donor}.patch').read_bytes()
        if name == 'tokio':
            # 1.52 has its own allowlist for clearing readiness on short
            # transfers. Tunix is already outside it in both directions.
            delta = delta.split(b'--- a/src/io/poll_evented.rs')[0]
        subprocess.run(
            ['patch', '-s', '-p1', '--batch', '--forward', '--fuzz=0', '--no-backup-if-mismatch'],
            cwd=crate, input=delta, check=True,
        )
    refresh(vendor)


def refresh(vendor):
    # Preserve the verified registry identity. Only update the file list
    # inside this private source tree after the reviewed patches.
    for name in (*ADAPT, 'mtu', 'quinn-udp'):
        crate = vendor / name
        checksum = crate / '.cargo-checksum.json'
        record = json.loads(checksum.read_bytes())
        for file in record['files']:
            record['files'][file] = hashlib.sha256((crate / file).read_bytes()).hexdigest()
        checksum.write_text(json.dumps(record, separators=(',', ':'), sort_keys=True))


if __name__ == '__main__':
    prepare(*map(Path, sys.argv[1:]))
