#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""SDK-relative native C compiler and dependency-tool entry points.

The host compiler supplies instruction generation and compiler-owned headers;
all target CRT, libc, pthread and library discovery come from the sysroot.
This file is copied into SDK/bin and must not import checkout-owned modules.
"""
import json
import os
from pathlib import Path
import shlex
import subprocess
import sys


def native_libraries(arguments, sysroot, static=False):
    """Resolve requested libraries without GCC's implicit host search paths.

    Explicit build-tree -L directories precede the target installation. GCC's
    own libgcc is the sole compiler-runtime exception; it supplies arithmetic
    helpers, not the host C/pthread/C++ runtimes. Preserve linker option order.
    """
    flattened = []
    wrapped = []
    for argument in arguments:
        parts = argument[4:].split(',') if argument.startswith('-Wl,') else [argument]
        flattened.extend(parts)
        wrapped.extend([argument.startswith('-Wl,')] * len(parts))
    directories = []
    for index, argument in enumerate(flattened):
        value = None
        if argument in ('-L', '--library-path') and index + 1 < len(flattened):
            value = flattened[index + 1]
        elif argument.startswith('-L'):
            value = argument[2:]
        elif argument.startswith('--library-path='):
            value = argument.split('=', 1)[1]
        if value is not None:
            if value.startswith(('/usr/', '/lib/', '/lib64/')):
                raise ValueError('host include/library directory refused: ' + value)
            directories.append(sysroot / value[1:].lstrip('/') if value.startswith('=') else Path(value))
    directories += [sysroot / 'usr/lib', sysroot / 'lib']
    runtime_static = static
    output = []
    index = 0
    while index < len(flattened):
        argument = flattened[index]
        linker = wrapped[index]
        name = None
        if argument in ('-Bstatic', '-static', '-static-pie'):
            static = True
        elif argument == '-Bdynamic':
            static = False
        if argument in ('-l', '--library'):
            index += 1
            if index >= len(flattened):
                raise ValueError('missing native library name')
            name = flattened[index]
        elif argument.startswith('-l') and argument != '-link':
            name = argument[2:]
        elif argument.startswith('--library='):
            name = argument.split('=', 1)[1]
        if name is not None:
            name = 'c' if name in ('pthread', 'dl') else name
            if name == 'c':
                # Core aliases cannot introduce a static pthread/libc copy into
                # an otherwise dynamic process, even inside -Bstatic brackets.
                core = sysroot / 'usr/lib' / ('libc.a' if runtime_static else 'libc.so')
                if not core.is_file():
                    raise ValueError('no native library for -lc')
                argument = str(core)
                # This was a linker input, even inside a configure probe
                # that set '-x c' for stdin. Keep it out of the C frontend.
                linker = True
                if not runtime_static and static:
                    output += ['-Wl,--push-state', '-Wl,-Bdynamic',
                               '-Wl,' + argument, '-Wl,--pop-state']
                    index += 1
                    continue
            elif name == 'gcc':
                argument = '-lgcc'
            else:
                if '/' in name or not name:
                    raise ValueError('invalid native library name: ' + name)
                files = [name[1:]] if name.startswith(':') else (
                    ['lib' + name + '.a'] if static else ['lib' + name + '.so', 'lib' + name + '.a'])
                found = next((directory / filename for directory in directories for filename in files
                              if (directory / filename).is_file()), None)
                if found is None:
                    raise ValueError('no native library for -l' + name)
                # Keep -l spelling: a shared object without DT_SONAME must
                # acquire a basename dependency, not the build tree's path.
                argument = '-l' + name
        output.append('-Wl,' + argument if linker else argument)
        index += 1
    return output


def main():
    sdk = Path(__file__).resolve().parent.parent
    metadata = json.loads((sdk / 'sdk.json').read_text())
    target = metadata['target']
    name = Path(sys.argv[0]).name.removeprefix(target + '-')
    args = sys.argv[1:]
    environment = os.environ.copy()
    for key in ('CPATH', 'C_INCLUDE_PATH', 'CPLUS_INCLUDE_PATH', 'LIBRARY_PATH',
                'GCC_EXEC_PREFIX', 'COMPILER_PATH', 'PKG_CONFIG_PATH'):
        environment.pop(key, None)
    sysroot = sdk / 'sysroot'
    if name == 'pkg-config':
        if any(char.isspace() for char in str(sysroot)):
            raise ValueError('pkg-config requires a whitespace-free SDK path')
        environment['PKG_CONFIG_SYSROOT_DIR'] = str(sysroot)
        environment['PKG_CONFIG_LIBDIR'] = ':'.join(str(sysroot / p) for p in
                                                 ('usr/lib/pkgconfig', 'usr/share/pkgconfig', 'lib/pkgconfig'))
        os.execvpe('pkg-config', ['pkg-config', *args], environment)
    if name not in ('gcc', 'cc'):
        command = shlex.split(metadata.get(name, name))
        if name == 'ld':
            args = [part.removeprefix('-Wl,') for part in native_libraries(
                args, sysroot, any(a in ('-r', '--relocatable', '-static') for a in args))]
            args += ['--sysroot=' + str(sysroot), '-L' + str(sysroot / 'usr/lib'), '-L' + str(sysroot / 'lib')]
            if '-r' not in args and '--relocatable' not in args:
                command += ['-z', 'shstk', '-z', 'now', '-z', 'relro', '-z', 'max-page-size=4096', '--hash-style=sysv']
        os.execvpe(command[0], command + args, environment)
    cc = shlex.split(environment.get('TUNIX_CC', metadata['cc']))
    if args == ['-dumpmachine']:
        print(target)
        return
    if args in (['-print-sysroot'], ['--print-sysroot']):
        print(sysroot)
        return
    if any(a in ('--version', '-dumpversion', '-dumpfullversion') for a in args):
        os.execvpe(cc[0], cc + args, environment)
    version = subprocess.check_output(cc + ['--version'], text=True, env=environment).splitlines()[0]
    if version != metadata['compiler_version']:
        raise ValueError('compiler version differs from exported SDK; rebuild the SDK')
    if len(args) == 1 and args[0].startswith('-print-file-name='):
        resource = args[0].split('=', 1)[1]
        native = {'crt1.o': sysroot / 'usr/lib/crt1.o',
                  'libc.a': sysroot / 'usr/lib/libc.a', 'libc.so': sysroot / 'usr/lib/libc.so'}
        if resource in native:
            print(native[resource])
            return
        if resource not in ('include', 'libgcc.a'):
            candidates = [sysroot / 'usr/lib' / resource, sysroot / 'lib' / resource]
            print(next((str(p) for p in candidates if p.is_file()), resource))
            return
        os.execvpe(cc[0], cc + args, environment)
    if any(a.startswith('-print-prog-name=') for a in args):
        if args == ['-print-prog-name=ld']:
            print(sdk / 'bin' / (target + '-ld'))
            return
        os.execvpe(cc[0], cc + args, environment)
    for i, arg in enumerate(args):
        if arg in ('-I', '-L', '-isystem') and i + 1 < len(args):
            value = args[i + 1]
        elif arg.startswith(('-I', '-L')):
            value = arg[2:]
        else:
            continue
        if value.startswith(('/usr/', '/lib/', '/lib64/')):
            raise ValueError('host include/library directory refused: ' + value)
    builtin = subprocess.check_output(cc + ['-print-file-name=include'], text=True, env=environment).strip()
    flags = metadata['flags']
    # PIC avoids executable COPY relocations for public libc data (stdin,
    # environ, etc.), which would split state from the shared runtime.
    command = cc + flags + ['-fPIC', '--sysroot=' + str(sysroot), '-std=gnu11', '-nostdinc',
        '-isystem', builtin, '-isystem', str(sysroot / 'usr/include'),
        '-U__linux__', '-U__linux', '-Ulinux', '-U__gnu_linux__', '-D__tunix__=1']
    linking = not any(a in ('-c', '-S', '-E', '-M', '-MM', '-fsyntax-only') for a in args)
    partial = any(a in ('-r', '-Wl,-r', '-Wl,--relocatable') for a in args)
    shared = '-shared' in args
    dynamic = (sysroot / 'lib/libc.so.1').exists() and not any(a in ('-static', '-static-pie') for a in args)
    if shared and not dynamic:
        raise ValueError('shared libraries require shared libc; use -static-pie for static executables')
    library = sysroot / 'usr/lib'
    if linking:
        args = native_libraries(args, sysroot, partial or not dynamic)
    if linking and not shared and not partial:
        command += [str(library / 'crt1.o')]
    if linking:
        command += ['-nostdlib']
    # Private profile builds use the target's runtime even though this
    # wrapper drives a hosted gcc with -nostdlib. Keep it out of probes
    # that only preprocess or compile, and out of the exported SDK.
    feedback = metadata.get('feedback')
    if feedback:
        for n in range(1, len(args)):
            if args[n - 1] == '-o' and os.path.isabs(args[n]):
                args[n] = os.path.relpath(args[n])
        command.extend(feedback['flags'])
    command += args
    if metadata.get('optimization', {}).get('lto') == 'off':
        command.append('-fno-lto')
    if feedback and linking and not partial:
        command.extend(['-x', 'none', *feedback['link']])
    if linking:
        command += ['-L' + str(library), '-L' + str(sysroot / 'lib')]
    if linking and partial:
        command += ['-no-pie']
    elif linking:
        command += ['-Wl,-z,shstk,-z,now,-z,relro,-z,max-page-size=4096']
        if not any('--hash-style' in arg for arg in args):
            command += ['-Wl,--hash-style=sysv']
        if shared:
            command += ['-shared', '-fPIC']
        elif dynamic:
            command += ['-pie', '-Wl,--dynamic-linker=/lib/ld-tunix.so']
        else:
            command += ['-static-pie']
        # A caller's -x language also applies to subsequent positional
        # arguments. Never feed libc.so or libc.a to cc1 as source text.
        command += ['-x', 'none']
        if dynamic or shared:
            command += ['-Wl,--push-state,-Bdynamic', str(library / 'libc.so'), '-lgcc', '-Wl,--pop-state']
        else:
            command += [str(library / 'libc.a'), '-lgcc']
    if linking and '-flto' in flags:
        command += ['-flto=jobserver' if '--jobserver-auth=' in environment.get('MAKEFLAGS', '') else '-flto=1']
    os.execvpe(command[0], command, environment)


if __name__ == '__main__':
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit('Tunix SDK: ' + str(error))
