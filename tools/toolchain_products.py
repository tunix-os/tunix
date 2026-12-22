#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Split the Canadian compiler install and matching target runtimes into target payloads."""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile

TRIPLE = 'x86_64-unknown-tunix'
VERSION = '15.2.0'


def stage(prefix, seed, output, gcc_source):
    def install(package, source, dest, strip=False):
        target = output / package / dest
        target.parent.mkdir(parents=True, exist_ok=True)
        if source.is_dir() and not source.is_symlink():
            shutil.copytree(source, target, symlinks=True, dirs_exist_ok=True)
        elif source.is_symlink():
            target.unlink(missing_ok=True)
            target.symlink_to(source.readlink())
        else:
            shutil.copy2(source, target)
            if strip:
                subprocess.run([prefix / 'bin' / (TRIPLE + '-strip'), '--strip-debug', target], check=True)

    support = Path('lib/gcc') / TRIPLE / VERSION
    helpers = Path('libexec/gcc') / TRIPLE / VERSION
    usr = Path('usr')
    for cmd in ('gcc', 'g++', 'cpp', 'gcov', 'gcov-dump', 'gcov-tool', 'gcc-ar', 'gcc-nm', 'gcc-ranlib'):
        install('gcc', seed / usr / 'bin' / cmd, usr / 'bin' / cmd, True)
    for alias, cmd in [('cc', 'gcc'), ('c++', 'g++')]:
        link = output / 'gcc/usr/bin' / alias
        link.unlink(missing_ok=True)
        link.symlink_to(cmd)
    for cmd in ('cc1', 'cc1plus', 'collect2', 'lto-wrapper', 'lto1', 'liblto_plugin.so'):
        install('gcc', seed / usr / helpers / cmd, usr / helpers / cmd, True)
    for name in ('include', 'include-fixed'):
        install('gcc', prefix / support / name, usr / support / name)
    for name in ('libgcc.a', 'libgcc_eh.a', 'libgcov.a', 'crtbeginS.o', 'crtendS.o'):
        install('libgcc', prefix / support / name, usr / support / name)
    for name in ('libgcc_s.so', 'libgcc_s.so.1', 'libstdc++.so', 'libstdc++.so.6', 'libstdc++.so.6.0.34',
                 'libstdc++.a', 'libstdc++exp.a', 'libsupc++.a'):
        source = prefix / TRIPLE / 'lib' / name
        install('libgcc' if name.startswith('libgcc') else 'libstdcxx',
                source, usr / 'lib' / name, '.so' in name)
    install('libstdcxx', prefix / TRIPLE / 'include/c++' / VERSION, usr / 'include/c++' / VERSION)
    for package in ('gcc', 'libgcc', 'libstdcxx'):
        for name in ('COPYING3', 'COPYING.RUNTIME'):
            install(package, gcc_source / name, usr / 'share/licenses' / package / name)
        for directory in (output / package).rglob('*'):
            if not directory.is_symlink() and directory.is_dir():
                directory.chmod(0o755)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for arg in ('prefix', 'seed', 'output', 'source'):
        parser.add_argument(arg, type=Path)
    args = parser.parse_args()
    output = args.output.resolve()
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmp:
        work = Path(tmp)
        tree = work / 'products'
        stage(args.prefix.resolve(), args.seed.resolve(), tree, args.source.resolve())
        if output.exists():
            output.rename(work / 'previous')
        try:
            tree.rename(output)
        except OSError:
            if (work / 'previous').exists():
                (work / 'previous').rename(output)
            raise
