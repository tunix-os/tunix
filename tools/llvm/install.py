#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2027 Tunix contributors
"""Install the supported native tools without copying any host generators."""

from pathlib import Path
import shutil
import subprocess
import sys


def install(build, dest):
    major = '23'
    prefix = dest / 'usr/lib' / ('llvm-' + major)
    commands = dest / 'usr/bin'
    commands.mkdir(parents=True)
    binary = prefix / 'bin'
    binary.mkdir(parents=True)
    (prefix / 'lib').mkdir()
    for name in ('clang', 'clang++', 'clang-cpp', 'lld', 'ld.lld', 'llc', 'opt',
                 'llvm-config', 'llvm-ar', 'llvm-ranlib', 'llvm-nm', 'llvm-objcopy',
                 'llvm-readobj', 'llvm-objdump', 'llvm-size', 'llvm-as', 'llvm-dis',
                 'llvm-link', 'llvm-profdata', 'llvm-strip', 'llvm-readelf', 'llvm-symbolizer'):
        # Keep aliases next to the private binaries. argv[0] selects the
        # driver mode and Clang searches its own directory for ld.lld.
        src = (build / 'bin' / name).resolve(strict=True)
        if not (binary / src.name).exists():
            shutil.copy2(src, binary / src.name)
        if src.name != name:
            (binary / name).symlink_to(src.name)
        versioned = name + '-' + major
        (commands / versioned).symlink_to('../lib/llvm-' + major + '/bin/' + name)
        # llvm-config belongs to the Rust SDK's LLVM version as well.
        if name != 'llvm-config':
            (commands / name).symlink_to(versioned)

    for name in ('libLLVM', 'libclang', 'libclang-cpp'):
        link = name + '.so'
        for library in (build / 'lib').glob(link + '.*'):
            shutil.copy2(library, dest / 'usr/lib' / library.name, follow_symlinks=False)
        soname = (build / 'lib' / link).readlink()
        (prefix / 'lib' / link).symlink_to('../../' + str(soname))

    # llvm-config searches the major-qualified linker name in its private libdir.
    (prefix / "lib" / f"libLLVM-{major}.so").symlink_to("libLLVM.so")

    shutil.copytree(build / 'lib/clang' / major / 'share', prefix / 'lib/clang' / major / 'share')

    # Install generated headers with the public ones, never CMake's
    # build-tree exports or caches containing developer file names.
    for part in ('llvm-headers', 'clang-headers', 'clang-resource-headers'):
        subprocess.run(['cmake', '--install', build, '--prefix', prefix,
                        '--component', part], check=True)


if __name__ == '__main__':
    install(*map(Path, sys.argv[1:]))
