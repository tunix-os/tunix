#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Compile/link native Tunix C using the built libc, never host libc headers/CRT."""
import argparse
import os
from pathlib import Path
import shlex
import subprocess
import sys


def main():
    parser = argparse.ArgumentParser(description=__doc__, allow_abbrev=False)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--cc', default='gcc')
    args, forwarded = parser.parse_known_args()
    root = Path(__file__).resolve().parent.parent
    build = args.build_dir.resolve()
    tokens = shlex.split((build / 'userspace/flags').read_text())
    flags = [flag for flag in tokens if flag.startswith('-') and not
             flag.startswith(('-std=', '-fno-exceptions', '-fno-rtti',
                              '-fno-threadsafe-statics', '-fno-use-cxa-atexit', '-Werror'))]
    compiler = shlex.split(args.cc)
    if any(flag in forwarded for flag in ('--version', '-dumpmachine', '-dumpversion')):
        return subprocess.call(compiler + forwarded)
    headers = subprocess.check_output(compiler + ['-print-file-name=include'], text=True).strip()
    command = compiler + flags + ['-std=gnu11', '-nostdinc', '-isystem', headers,
                                  '-I' + str(root / 'userspace/include'),
                                  '-I' + str(root / 'include'), '-U__linux__', '-U__linux',
                                  '-Ulinux', '-U__gnu_linux__', '-D__tunix__=1']
    relocatable = any(flag in forwarded for flag in ('-r', '-Wl,-r', '-Wl,--relocatable'))
    linking = not any(flag in forwarded for flag in ('-c', '-S', '-E', '-M', '-MM'))
    if linking and not relocatable:
        # Introduce main before scanning archives that may contain the entry.
        command.append(str(build / 'userspace/libc/entry.o'))
    # Upstream ports build their own static archives. Resolve them explicitly
    # beneath BUILD_DIR so -l cannot accidentally select a host shared library.
    directories = []
    for index, flag in enumerate(forwarded):
        if flag.startswith('-L'):
            if len(flag) == 2 and index + 1 == len(forwarded):
                continue
            value = flag[2:] if len(flag) > 2 else forwarded[index + 1]
            directory = Path(value).resolve()
            if directory.is_relative_to(build):
                directories.append(directory)
    for flag in forwarded:
        if flag == '-lc':
            command.append(str(build / 'userspace/libc.a'))
        elif flag.startswith('-l') and flag != '-lgcc':
            archives = [directory / ('lib' + flag[2:] + '.a') for directory in directories]
            archive = next((path for path in archives
                            if path.is_file() and path.resolve().is_relative_to(build)), None)
            if archive is None:
                print(f"native-cc: no native static archive for {flag}", file=sys.stderr)
                return 1
            command.append(str(archive))
        else:
            command.append(flag)
    if relocatable:
        # Partial links combine port objects; they must not acquire CRT/libc.
        command += ['-nostdlib', '-no-pie']
    elif linking:
        command += ['-nostdlib', '-static-pie',
                    '-Wl,-z,shstk,-z,now,-z,relro,--gc-sections',
                    str(build / 'userspace/libc.a'), '-lgcc']
    if linking and '-flto' in flags:
        command += ['-flto=jobserver' if '--jobserver-auth=' in os.environ.get('MAKEFLAGS', '')
                    else '-flto=1']
    os.execvp(command[0], command)


if __name__ == '__main__':
    sys.exit(main())
