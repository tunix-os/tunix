#!/usr/bin/env python3
"""Build the BusyBox submodule with the native Tunix compiler wrapper."""
import argparse
import fcntl
import os
import hashlib
import json
import shutil
import re
from pathlib import Path
import shlex
import subprocess


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, default=Path('build'))
    parser.add_argument('--cc', default='gcc')
    parser.add_argument('--host-cc', default='gcc')
    parser.add_argument('--source-only', action='store_true')
    parser.add_argument('--jobs', type=int, default=2)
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
    with (ports / 'busybox.lock').open('w') as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        if args.source_only:
            print(source)
            return
        # Recompile after native header/compiler changes; upstream dependencies
        # do not describe our wrapper's implicit inputs.
        wrapper = shlex.join(['python3', str(root / 'tools/native-cc.py'),
                              '--build-dir', str(build), '--cc', args.cc])
        output = ports / 'busybox-native-build'
        output.mkdir(exist_ok=True)
        command = ['make', '-C', str(source), 'O=' + str(output), 'CC=' + wrapper,
                   'HOSTCC=' + args.host_cc, 'CROSS_COMPILE=']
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
        if ('EXEC (Executable file)' not in headers or 'SHSTK' not in headers or
                'INTERP' in headers or '(NEEDED)' in headers):
            raise RuntimeError('BusyBox must be a static executable with CET shadow stacks')
        undefined = subprocess.check_output(['nm', '-u', str(elf)], text=True)
        if undefined.strip():
            raise RuntimeError('BusyBox has unresolved symbols: ' + undefined)
        # Preserve source identity, including local development edits, with the ELF.
        revision = subprocess.check_output(['git', '-C', str(source), 'rev-parse', 'HEAD'], text=True).strip()
        diff = subprocess.check_output(['git', '-C', str(source), 'diff', 'HEAD', '--binary'])
        evidence = dict(revision=revision, dirty=bool(diff),
                        diff_sha256=hashlib.sha256(diff).hexdigest(),
                        config_sha256=hashlib.sha256(config.read_bytes()).hexdigest(),
                        elf_sha256=hashlib.sha256(elf.read_bytes()).hexdigest(),
                        cc=args.cc, host_cc=args.host_cc)
        (output / 'tunix-build.json').write_text(json.dumps(evidence, indent=2) + '\n')
        destination = build / 'userspace/busybox.elf'
        shutil.copyfile(elf, destination)
        print('Built native BusyBox: ' + str(destination))


if __name__ == '__main__':
    main()
