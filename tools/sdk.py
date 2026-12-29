#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Export public headers and native runtime artifacts into a relocatable SDK."""
import argparse
import fcntl
import json
import os
from pathlib import Path
import shlex
import shutil
import subprocess
import tempfile


def _export(build, output, cc, ar, ranlib):
    """Publish a complete SDK; executable paths are relative to its directory."""
    root = Path(__file__).resolve().parents[1]
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='sdk-', dir=output.parent) as temporary:
        stage = Path(temporary) / 'sdk'
        headers = stage / 'sysroot/usr/include'
        shutil.copytree(root / 'userspace/include', headers)
        shutil.copytree(root / 'include/tunix', headers / 'tunix', dirs_exist_ok=True)
        from driver_sdk import install as install_driver_sdk
        install_driver_sdk(stage / 'sysroot', build / 'generated/driver-contract')
        library = stage / 'sysroot/usr/lib'
        library.mkdir(parents=True)
        shutil.copyfile(build / 'userspace/libc.a', library / 'libc.a')
        shutil.copyfile(build / 'userspace/libc/entry.o', library / 'crt1.o')
        runtime = stage / 'sysroot/lib'
        runtime.mkdir()
        for name in ('libtunix-device', 'libtunix-audio'):
            shutil.copyfile(build / f'userspace/{name}.a', library / f'{name}.a')
            shutil.copyfile(build / f'userspace/{name}.so.1', runtime / f'{name}.so.1')
            (library / f'{name}.so').symlink_to(f'../../lib/{name}.so.1')
        licenses = stage / 'sysroot/usr/share/licenses/tunix-runtime'
        licenses.mkdir(parents=True)
        shutil.copyfile(root / 'LICENSE', licenses / 'COPYING')
        shutil.copyfile(root / 'userspace/libc/upstream/musl/COPYRIGHT', licenses / 'musl-COPYRIGHT')
        for source, name in [('userspace/ld.so', 'ld-tunix.so'),
                             ('userspace/libc.so.1', 'libc.so.1')]:
            if (build / source).is_file():
                shutil.copyfile(build / source, runtime / name)
        if (runtime / 'libc.so.1').exists():
            (library / 'libc.so').symlink_to('../../lib/libc.so.1')
        flags = [flag for flag in shlex.split((build / 'userspace/flags').read_text())
                 if flag.startswith('-') and not flag.startswith(('-std=', '-fno-exceptions',
                    '-fno-rtti', '-fno-threadsafe-statics', '-fno-use-cxa-atexit', '-Werror'))
                 and flag != '-ffreestanding']
        # SDK clients use normal C builtin optimizations (not host headers/libs).
        # Libc/loader/bootstrap artifacts above keep their freestanding builds.
        flags.append('-fhosted')
        if '-flto' in flags:
            # Resolve runtime IR before a hosted application's WPA can discard
            # ABI functions and then generate new builtin references to them.
            # Like the kernel's native partial link, this keeps internal LTO,
            # function sections, TLS, IFUNCs and the separate native CRT entry.
            native = stage / 'libc-native.o'
            runtime_flags = [flag for flag in flags if flag != '-fhosted']
            lto = '-flto=jobserver' if '--jobserver-auth=' in os.environ.get('MAKEFLAGS', '') else '-flto=1'
            subprocess.run(shlex.split(cc) + runtime_flags +
                           ['-ffreestanding', '-nostdlib', '-no-pie', '-r',
                            '-flinker-output=nolto-rel', lto,
                            '-Wl,--whole-archive', str(build / 'userspace/libc.a'),
                            '-Wl,--no-whole-archive', '-o', str(native)], check=True, close_fds=False)
            (library / 'libc.a').unlink()
            subprocess.run(shlex.split(ar) + ['rcs', str(library / 'libc.a'), str(native)], check=True)
            native.unlink()
        metadata = dict(version=1, target='x86_64-unknown-tunix', cc=cc, ar=ar,
                        ranlib=ranlib, flags=flags,
                        compiler_version=subprocess.check_output(shlex.split(cc) + ['--version'], text=True).splitlines()[0])
        metadata['tpkg_target'] = json.loads((root / 'tools/tpkg-target.json').read_text())
        metadata['ld'] = subprocess.check_output(shlex.split(cc) + ['-print-prog-name=ld'], text=True).strip()
        metadata['tool_versions'] = {tool: subprocess.check_output(shlex.split(command) + ['--version'], text=True).splitlines()[0]
                                     for tool, command in [('ld', metadata['ld']), ('ar', ar), ('ranlib', ranlib),
                                                           ('nm', 'nm'), ('strip', 'strip'), ('readelf', 'readelf')]}
        (stage / 'sdk.json').write_text(json.dumps(metadata, indent=2) + '\n')
        shutil.copytree(root / 'tools/cmake', stage / 'cmake')
        commands = stage / 'bin'
        commands.mkdir()
        shutil.copyfile(root / 'tools/sdk_tool.py', commands / 'sdk-tool')
        (commands / 'sdk-tool').chmod(0o755)
        for name in ('gcc', 'cc', 'ld', 'ar', 'ranlib', 'nm', 'strip', 'readelf', 'pkg-config'):
            (commands / ('x86_64-unknown-tunix-' + name)).symlink_to('sdk-tool')
        for directory in stage.rglob('*'):
            if directory.is_dir() and not directory.is_symlink():
                directory.chmod(0o755)
            elif directory.is_file() and not directory.is_symlink():
                executable = directory.parent in (commands, runtime, stage / 'sysroot/usr/bin')
                directory.chmod(0o755 if executable else 0o644)
        # Replacing an SDK is explicit host staging, never a live target install.
        old = output.with_name(output.name + '.previous')
        if old.exists():
            shutil.rmtree(old)
        if output.exists():
            output.rename(old)
        try:
            stage.rename(output)
        except BaseException:
            if old.exists():
                old.rename(output)
            raise
        if old.exists():
            shutil.rmtree(old)
    print('Exported native C SDK: ' + str(output))


def export(build, output, cc, ar, ranlib):
    """Serialize publication against builds snapshotting this SDK."""
    root = Path(__file__).resolve().parents[1]
    if output == build or output in build.parents or output == root or output in root.parents:
        raise ValueError('SDK output must not contain the checkout or build directory')
    for candidate in (output, output.with_name(output.name + '.previous')):
        if candidate.exists() and not (candidate / 'sdk.json').is_file():
            raise ValueError('refusing to replace an unrecognized SDK directory: ' + str(candidate))
    output.parent.mkdir(parents=True, exist_ok=True)
    with output.with_name(output.name + '.lock').open('a') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        _export(build, output, cc, ar, ranlib)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--cc', default='gcc')
    parser.add_argument('--ar', default='gcc-ar')
    parser.add_argument('--ranlib', default='gcc-ranlib')
    args = parser.parse_args()
    export(args.build_dir.resolve(), args.output.resolve(), args.cc, args.ar, args.ranlib)
