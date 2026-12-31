#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Build the Tunix Mesa winsys with x86-64 GNU/Linux calling conventions."""

import json
import os
from pathlib import Path
import shutil
import subprocess
import sys
import tarfile
import tempfile

from archives import pinned

ROOT = Path(__file__).resolve().parents[2]
PORTS = ROOT / 'ports'


def recipe(name):
    return json.loads((PORTS / name / 'package.json').read_text())


def configure_args(name):
    """Use the same default backends as the native port, including recipe features."""
    port = recipe(name)
    yield from port['configure_args']
    for _, feature in sorted(port.get('features', {}).items()):
        choice = feature.get('on' if feature['default'] else 'off', {})
        yield from choice.get('configure_args', ())


def source(name, base, cache):
    pin = recipe(name)['source']
    archive = cache / Path(pin['url']).name
    pinned(archive, pin['url'], pin['sha256'])
    with tarfile.open(archive) as package:
        package.extractall(base, filter='data')
    return base / (name + '-' + recipe(name)['package_version'])


def prepare(build, jobs, flags):
    cache = build / 'downloads'
    cache.mkdir(parents=True, exist_ok=True)
    destination = build / 'linux-render'
    with tempfile.TemporaryDirectory(dir=build) as work:
        base = Path(work)
        output = base / 'out'
        common = ['--wrap-mode=nofallback', '--libdir=lib']
        ninja = ['ninja', '-j', jobs, '-C']
        # The scanner and its generated code match the protocol version
        # used in the port. Host tools run here. No guest program does.
        wayland = source('wayland', base, cache)
        env = dict(os.environ, CFLAGS=' '.join(flags), CXXFLAGS=' '.join(flags))
        subprocess.run(
            [
                'meson',
                'setup',
                base / 'wl',
                wayland,
                '--prefix',
                output,
                *common,
                *configure_args('wayland'),
            ],
            env=env,
            check=True,
        )
        subprocess.run([*ninja, base / 'wl', 'install'], check=True)
        shutil.copyfile(wayland / 'COPYING', output / 'COPYING.wayland')

        mesa = source('mesa', base, cache)
        patches = PORTS / 'mesa/patches'
        for entry in (patches / 'series').read_text().splitlines():
            if entry and not entry.startswith('#'):
                subprocess.run(
                    ['patch', '--batch', '-p1', '-i', patches / entry], cwd=mesa, check=True
                )
        shutil.copyfile(mesa / 'docs/license.rst', output / 'license.mesa')
        includes = output / 'include/tunix'
        includes.mkdir()
        shutil.copyfile(ROOT / 'userspace/include/tunix/ipc.h', includes / 'ipc.h')
        lib = output / 'lib'
        pc = lib / 'pkgconfig'
        data = PORTS / 'tunix-wayland-protocols/data'
        (pc / 'tunix-wayland-protocols.pc').write_text(
            f'pkgdatadir={data}\nName: tunix-wayland-protocols\n'
            'Description: Tunix render buffer description\nVersion: 1\n'
        )
        # Select the Tunix port, not a Linux DRM backend. Use only the host
        # Linux compiler/sysroot and the shared Tunix protocol declarations.
        cross = base / 'linux-abi.ini'
        options = [
            *flags,
            # The Linux ABI bridge only implements packet/control exchanges.
            '-DTUNIX_RENDER_CONTROL_ONLY',
            '-D__tunix__',
            '-I' + str(ROOT / 'include'),
            '-I' + str(output / 'include'),
        ]
        linker = ['-L' + str(lib), '-Wl,-z,now,-z,relro', '-l:libtunix-render.so.1']
        subprocess.run(
            [
                'gcc',
                *options,
                '-fPIC',
                '-shared',
                '-Wall',
                '-Werror',
                '-Wl,-z,now,-z,relro,-z,defs,-soname,libtunix-render.so.1',
                ROOT / 'userspace/linux/render.c',
                ROOT / 'userspace/libc/render_client.c',
                '-o',
                lib / 'libtunix-render.so.1',
            ],
            check=True,
        )
        cross.write_text(
            "[binaries]\nc='gcc'\ncpp='g++'\nar='ar'\nstrip='strip'\npkg-config='pkg-config'\n"
            "[host_machine]\nsystem='tunix'\ncpu_family='x86_64'\ncpu='x86_64'\nendian='little'\n"
            "[properties]\nneeds_exe_wrapper=true\n[built-in options]\n"
            f"c_args={options!r}\ncpp_args={options!r}\nc_link_args={linker!r}\n"
            f"cpp_link_args={linker!r}\npkg_config_path=['{pc}']\n"
        )
        env = dict(os.environ, PATH=str(output / 'bin') + ':' + os.environ['PATH'])
        subprocess.run(
            [
                'meson',
                'setup',
                base / 'gl',
                mesa,
                '--cross-file',
                cross,
                '--prefix',
                '/usr',
                *common,
                '-Dgallium-va=disabled',
                '-Dglvnd=disabled',
                *configure_args('mesa'),
            ],
            check=True,
            env=env,
        )
        subprocess.run(
            [*ninja, base / 'gl', 'install'],
            check=True,
            env=dict(env, DESTDIR=str(base / 'install')),
        )
        shutil.copytree(base / 'install/usr/lib', lib, dirs_exist_ok=True, symlinks=True)
        shutil.copytree(
            base / 'install/usr/include', output / 'include', dirs_exist_ok=True, symlinks=True
        )
        if destination.exists():
            destination.rename(base / 'previous')
        output.rename(destination)


if __name__ == '__main__':
    prepare(Path(sys.argv[1]).resolve(), sys.argv[2], sys.argv[3:])
