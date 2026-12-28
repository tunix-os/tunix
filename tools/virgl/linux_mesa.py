#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Build isolated EGL stacks for comparing guests or diagnosing a host driver."""

import argparse
import hashlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tarfile
import tempfile

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent))
from port_sources import fetch_file

MESA = HERE.parents[1] / 'ports/mesa'
NIR_EXPORT = MESA / 'patches/0005-nir-feedback-export.patch'
PATCHES = {
    'virgl': (MESA / 'patches/0004-virgl-range-units.patch', NIR_EXPORT,
              MESA / 'patches/0006-virgl-shader-vote.patch'),
    'radeonsi': (NIR_EXPORT, HERE / 'mesa/radeonsi-depth.patch'),
}


def prepare(directory, src, source, patches=()):
    """Share verified source archives with ports, never their target libraries."""
    checksum = source['sha256']
    archive = MESA.parents[1] / 'build/distfiles' / (checksum + '.tar')
    if not archive.exists():
        archive = directory / (checksum + '.tar.xz')
    fetch_file(source['url'], archive, checksum)
    if not src.is_dir():
        with tempfile.TemporaryDirectory(dir=src.parent) as tmp:
            with tarfile.open(archive) as tar:
                tar.extractall(tmp, filter='data')
            tree, = Path(tmp).iterdir()
            for patch in patches:
                subprocess.run(['patch', '--batch', '--fuzz=0', '-p1', '-i', patch],
                               cwd=tree, stdout=sys.stderr, check=True)
            tree.rename(src)


def build(directory, driver, jobs, cflags, wayland):
    """Use the guest recipe's exact sources, without applying its OS port."""
    source = json.loads((MESA / 'package.json').read_text())['source']
    patches = PATCHES[driver]
    digest = hashlib.sha256(Path(__file__).read_bytes())
    digest.update(source['sha256'].encode())
    digest.update(cflags.encode())
    for patch in patches:
        digest.update(patch.read_bytes())
    if wayland:
        protocols = json.loads((MESA.parent / 'wayland-protocols/package.json').read_text())['source']
        digest.update(protocols['sha256'].encode())
    build_dir = directory / (driver + '-' + digest.hexdigest()[:16])
    build_dir.mkdir(parents=True, exist_ok=True)
    src = build_dir / 'src'
    prepare(directory, src, source, patches)
    obj, prefix = build_dir / 'obj', build_dir / 'local'
    if wayland:
        # The windowed EGL backend needs newer protocol XML on some hosts.
        # Only install data here. Keep using the host's Wayland client ABI.
        xml = build_dir / 'protocols'
        prepare(directory, xml, protocols)
        subprocess.run(['meson', 'setup', build_dir / 'xml', xml, '--prefix', prefix,
                        '--wrap-mode=nofallback', '-Dtests=false'], stdout=sys.stderr, check=True)
        subprocess.run(['ninja', '-j', str(jobs), '-C', build_dir / 'xml', 'install'],
                       stdout=sys.stderr, check=True)
        os.environ['PKG_CONFIG_PATH'] = os.pathsep.join(filter(None, [
            str(prefix / 'share/pkgconfig'), os.environ.get('PKG_CONFIG_PATH')]))

    # The Linux guest uses DRM. The optional host driver supplies EGL to
    # QEMU. Neither overwrites system libraries.
    llvm = 'enabled' if driver == 'radeonsi' else 'disabled'
    subprocess.run(['meson', 'setup', obj, src, '--prefix', prefix, '--libdir=lib',
                    '--wrap-mode=nofallback', '--buildtype=release',
                    '-Dplatforms=' + ('wayland' if wayland else ''),
                    '-Dglx=disabled', '-Dglvnd=enabled',
                    '-Degl=enabled', '-Dgbm=enabled', '-Dgles2=enabled',
                    '-Dgallium-drivers=' + driver, '-Dvulkan-drivers=', '-Dllvm=' + llvm,
                    '-Dc_args=' + cflags, '-Dcpp_args=' + cflags],
                   stdout=sys.stderr, check=True)
    subprocess.run(['ninja', '-j', str(jobs), '-C', obj, 'install'],
                   stdout=sys.stderr, check=True)
    return prefix


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('driver', choices=PATCHES)
    parser.add_argument('--wayland', action='store_true',
                        help='also support GTK QEMU on a host Wayland display')
    parser.add_argument('--directory', type=Path, default=Path('build/tools/virgl-mesa'))
    parser.add_argument('--cflags', default='-march=x86-64-v3',
                        help='extra C/C++ flags for this private Mesa build')
    parser.add_argument('-j', '--jobs', required=True, type=int)
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('jobs must be positive')
    if args.wayland and args.driver != 'radeonsi':
        parser.error('--wayland selects the host EGL platform, use it with radeonsi')
    print(build(args.directory.resolve(), args.driver, args.jobs, args.cflags, args.wayland))
