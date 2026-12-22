#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Check the installed compiler and prepare the exact executables for the guest."""
import argparse
from pathlib import Path
import subprocess
import shutil
import tempfile

from ports import Ports


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, default=Path('build'))
    parser.add_argument('--prefix', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    args = parser.parse_args()
    compiler = args.prefix.resolve() / 'bin/x86_64-unknown-tunix-gcc'
    target = subprocess.check_output([compiler, '-dumpmachine'], text=True).strip()
    if target != 'x86_64-unknown-tunix':
        raise ValueError('unexpected compiler target: ' + target)
    output = args.output.resolve()
    output.mkdir(parents=True, exist_ok=True)
    src = Path(__file__).resolve().parents[1] / 'tests/toolchain/target.c'
    for kind, flags in [('dynamic', []), ('static', ['-static-pie']),
                        ('shared', ['-shared']), ('relocatable', ['-r', '-nostdlib'])]:
        path = output / ('gnu-' + kind)
        subprocess.run([compiler, '-O2', *flags, src, '-o', path], check=True)
        info = subprocess.check_output(['readelf', '-Wlhdn', path], text=True)
        if kind == 'relocatable':
            if 'REL (Relocatable file)' not in info:
                raise ValueError('partial link produced the wrong ELF type')
            continue
        if 'DYN ' not in info or 'SHSTK' not in info or ' RWE ' in info:
            raise ValueError('incorrect ELF protection/type for ' + kind)
        if ('/lib/ld-tunix.so' in info) != (kind == 'dynamic'):
            raise ValueError('unexpected interpreter in ' + kind)
        if kind == 'static' and '(NEEDED)' in info:
            raise ValueError('static PIE has a dependency')
    subprocess.run([compiler, '-O2', '-fstack-protector-strong', src.with_name('protector.c'),
                    '-o', output / 'gnu-protector'], check=True)
    cxx = compiler.with_name('x86_64-unknown-tunix-g++')
    for source, flags, name in [('exception.cpp', ['-shared', '-Wl,-soname,libgnu-probe.so'], 'libgnu-probe.so'),
                                ('hosted.cpp', ['-Wl,--export-dynamic'], 'gnu-hosted')]:
        subprocess.run([cxx, '-std=c++20', '-O2', *flags, src.with_name(source), '-o', output / name], check=True)
    for library in ('libgcc_s.so.1', 'libstdc++.so.6', 'libm.so.1'):
        path = subprocess.check_output([cxx, '-print-file-name=' + library], text=True).strip()
        shutil.copyfile(path, output / library)
    # Build the exact same port with both drivers outside the package cache.
    # Its editor script exercises reading, mutation and fs output in the guest.
    build = args.build_dir.resolve()
    sdk = build / 'sdk/bin/x86_64-unknown-tunix-gcc'
    ed, _ = Ports(build).prepare('ed')
    for name, cc in [('gnu-ed', compiler), ('sdk-ed', sdk)]:
        with tempfile.TemporaryDirectory(dir=output) as native:
            subprocess.run([ed / 'configure', '--prefix=/usr', 'CC=' + str(cc), 'CFLAGS=-O2'],
                           cwd=native, check=True)
            subprocess.run(['make'], cwd=native, close_fds=False, check=True)
            shutil.copy2(Path(native) / 'ed', output / name)
    print('Verified target compiler and four ELF link modes')


if __name__ == '__main__':
    main()
