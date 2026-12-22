#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Build the BusyBox submodule with the native Tunix compiler wrapper."""
import argparse
from contextlib import ExitStack
import fcntl
import os
import hashlib
import json
import shutil
import re
from pathlib import Path
import shlex
import subprocess


def fingerprint(root, source, build, cc, host_cc, ar, ranlib, sdk=None):
    digest = hashlib.sha256()
    paths = [root / 'tools/build-busybox.py', root / 'tools/native-cc.py',
             root / 'ports/busybox/config', root / 'ports/busybox/applets',
             root / 'userspace/linker.ld', build / 'userspace/libc.a',
             build / 'userspace/libc/entry.o', build / 'userspace/flags']
    for directory in (root / 'userspace/include', root / 'include'):
        paths.extend(p for p in directory.rglob('*') if p.is_file())
    paths.extend(source / os.fsdecode(name) for name in subprocess.check_output(
        ['git', '-C', str(source), 'ls-files', '-cz', '--others', '--exclude-standard']).split(b'\0') if name)
    for path in sorted(set(paths)):
        digest.update(str(path).encode() + b'\0')
        digest.update(path.read_bytes() if path.is_file() else b'<deleted>')
    digest.update(subprocess.check_output(['git', '-C', str(source), 'rev-parse', 'HEAD']))
    for tool in (cc, host_cc, 'ld', ar, ranlib, 'readelf', 'nm'):
        digest.update(tool.encode() + subprocess.check_output(shlex.split(tool) + ['--version']))
    if sdk:
        from ports import digest as tree_digest
        digest.update(tree_digest(sdk).encode())
    return digest.hexdigest()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, default=Path('build'))
    parser.add_argument('--cc', default='gcc')
    parser.add_argument('--host-cc', default='gcc')
    parser.add_argument('--ar', default='gcc-ar')
    parser.add_argument('--ranlib', default='gcc-ranlib')
    parser.add_argument('--source-only', action='store_true')
    parser.add_argument('--jobs', type=int, default=2)
    parser.add_argument('--sdk', type=Path, help='use an exported native SDK in static mode')
    args = parser.parse_args()
    if args.jobs < 1:
        parser.error('--jobs must be positive')
    root = Path(__file__).resolve().parent.parent
    build = args.build_dir.resolve()
    ports = build / 'ports'
    ports.mkdir(parents=True, exist_ok=True)
    source = root / 'busybox'
    if not (source / 'Makefile').is_file():
        raise RuntimeError('Initialize the busybox submodule before building')
    environment = os.environ.copy()
    for key in ('MAKEFLAGS', 'MFLAGS', 'MAKEOVERRIDES', 'MAKELEVEL',
                'CPATH', 'C_INCLUDE_PATH', 'CPLUS_INCLUDE_PATH', 'LIBRARY_PATH'):
        environment.pop(key, None)
    environment['LC_ALL'] = 'C'
    environment['TZ'] = 'UTC'
    environment['SOURCE_DATE_EPOCH'] = subprocess.check_output(
        ['git', '-C', str(source), 'show', '-s', '--format=%ct', 'HEAD'], text=True).strip()
    with ExitStack() as resources, (ports / 'busybox.lock').open('w') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if args.sdk:
            sdk = args.sdk.resolve()
            sdk_lock = resources.enter_context(sdk.with_name(sdk.name + '.lock').open('a'))
            fcntl.flock(sdk_lock, fcntl.LOCK_SH)
        if args.source_only:
            print(source)
            return
        input_hash = fingerprint(root, source, build, args.cc, args.host_cc, args.ar, args.ranlib,
                                 args.sdk.resolve() if args.sdk else None)
        output = ports / 'busybox-native-build'
        destination = build / 'userspace/busybox.elf'
        record = output / 'tunix-build.json'
        if record.is_file() and destination.is_file():
            try:
                previous = json.loads(record.read_text())
            except (ValueError, OSError):
                previous = {} # An interrupted metadata write is a cache miss.
            if (previous.get('input_sha256') == input_hash and
                    previous.get('elf_sha256') == hashlib.sha256(destination.read_bytes()).hexdigest()):
                print('Native BusyBox unchanged: ' + str(destination))
                return
        # Recompile after native header/compiler changes; upstream dependencies
        # do not describe our wrapper's implicit inputs.
        wrapper = shlex.join(['python3', str(root / 'tools/native-cc.py'),
                              '--build-dir', str(build), '--cc', args.cc])
        if args.sdk:
            wrapper = shlex.join([str(args.sdk.resolve() / 'bin/x86_64-unknown-tunix-gcc'), '-static-pie'])
        output = ports / 'busybox-native-build'
        output.mkdir(exist_ok=True)
        command = ['make', '-C', str(source), 'O=' + str(output), 'CC=' + wrapper,
                   'HOSTCC=' + args.host_cc, 'CROSS_COMPILE=',
                   'AR=' + args.ar, 'RANLIB=' + args.ranlib]
        # Start from an explicit minimal configuration, never a Linux defconfig.
        subprocess.run(command + ['clean'], env=environment, check=True)
        subprocess.run(command + ['allnoconfig'], env=environment, check=True)
        config = output / '.config'
        text = config.read_text()
        for option in (root / 'ports/busybox/config').read_text().splitlines():
            if not option or option.startswith('#'):
                continue
            name = option.split('=', 1)[0]
            text = '\n'.join(line for line in text.splitlines()
                             if not line.startswith(name + '=') and
                             line != '# ' + name + ' is not set') + '\n' + option + '\n'
        config.write_text(text)
        subprocess.run(command + ['oldconfig'], input='\n' * 2048,
                       text=True, env=environment, check=True)
        subprocess.run(command + ['-j' + str(args.jobs)], env=environment, check=True)
        applets = re.findall(r'^"([^"\n]+)" "\\0"',
                             (output / 'include/applet_tables.h').read_text(), re.MULTILINE)
        expected = (root / 'ports/busybox/applets').read_text().splitlines()
        if sorted(applets) != sorted(expected):
            raise RuntimeError('Unexpected native applet set: ' + repr(applets))
        elf = output / 'busybox_unstripped'
        headers = subprocess.check_output(['readelf', '-hlndW', str(elf)], text=True)
        if ('DYN (Position-Independent Executable file)' not in headers or 'SHSTK' not in headers or
                'INTERP' in headers or '(NEEDED)' in headers):
            raise RuntimeError('BusyBox must be a static PIE with CET shadow stacks')
        undefined = subprocess.check_output(['nm', '-u', str(elf)], text=True)
        if undefined.strip():
            raise RuntimeError('BusyBox has unresolved symbols: ' + undefined)
        # Preserve source identity, including local development edits, with the ELF.
        revision = subprocess.check_output(['git', '-C', str(source), 'rev-parse', 'HEAD'], text=True).strip()
        diff = subprocess.check_output(['git', '-C', str(source), 'diff', 'HEAD', '--binary'])
        evidence = dict(input_sha256=input_hash, revision=revision, dirty=bool(diff),
                        diff_sha256=hashlib.sha256(diff).hexdigest(),
                        config_sha256=hashlib.sha256(config.read_bytes()).hexdigest(),
                        elf_sha256=hashlib.sha256(elf.read_bytes()).hexdigest(),
                        cc=args.cc, host_cc=args.host_cc)
        staged = destination.with_suffix('.elf.tmp')
        shutil.copyfile(elf, staged)
        staged.replace(destination)
        record.write_text(json.dumps(evidence, indent=2) + '\n')
        print('Built native BusyBox: ' + str(destination))


if __name__ == '__main__':
    main()
