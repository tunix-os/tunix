#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise the fork on Linux; this is not Tunix executable validation."""
import argparse
import os
from pathlib import Path
import socket
import subprocess


def run(command, environment, **options):
    return subprocess.run(command, env=environment, check=True, **options)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, default=Path('build'))
    parser.add_argument('--cc', default='gcc')
    args = parser.parse_args()
    root = Path(__file__).resolve().parent.parent
    environment = os.environ.copy()
    for key in ('MAKEFLAGS', 'MFLAGS', 'MAKEOVERRIDES', 'MAKELEVEL'):
        environment.pop(key, None)
    environment.update(SOURCE_DATE_EPOCH='1', LC_ALL='C', TZ='UTC')
    for inet in (False, True):
        name = 'busybox-host-inet' if inet else 'busybox-host-native'
        output = args.build_dir.resolve() / 'ports' / name
        output.mkdir(parents=True, exist_ok=True)
        command = ['make', '-C', str(root / 'busybox'), 'O=' + str(output),
                   'CC=' + args.cc, 'HOSTCC=' + args.cc]
        run(command + ['allnoconfig'], environment, stdout=subprocess.DEVNULL)
        profile = (root / 'ports/busybox/config').read_text()
        if inet:
            profile = profile.replace('CONFIG_FEATURE_INET=n', 'CONFIG_FEATURE_INET=y')
            profile = profile.replace('CONFIG_TUNIX_NATIVE=y', 'CONFIG_TUNIX_NATIVE=n')
            profile += '\nCONFIG_HOSTNAME=y\n'
        text = (output / '.config').read_text()
        for line in profile.splitlines():
            if not line or line.startswith('#'):
                continue
            key = line.split('=')[0]
            text = '\n'.join(item for item in text.splitlines()
                             if not item.startswith(key + '=') and
                             item != '# ' + key + ' is not set') + '\n' + line + '\n'
        (output / '.config').write_text(text)
        run(command + ['oldconfig'], environment, input='\n' * 2048,
            text=True, stdout=subprocess.DEVNULL)
        run(command + ['-j4'], environment)
        executable = str(output / 'busybox')
        for applet, status in [('true', 0), ('false', 1), ('missing-applet', 127)]:
            assert subprocess.run([executable, applet], capture_output=True).returncode == status
        assert subprocess.check_output([executable, 'echo', 'native', 'port']) == b'native port\n'
        limits = subprocess.check_output([executable, 'sh', '-c', 'ulimit -a'], text=True)
        assert 'stack size (kb)' in limits and '(-s)' in limits
        assert subprocess.check_output([executable, 'sh', '-c', 'ulimit -Hs']).strip()
        data = b'a\x00b\n' * 3000
        assert subprocess.check_output([executable, 'cat'], input=data) == data
        assert subprocess.run([executable, 'cat', str(output / 'absent')], capture_output=True).returncode == 1
        if inet:
            assert subprocess.check_output([executable, 'hostname']).decode().strip() == socket.gethostname()
        print('PASS: host BusyBox profile inet=' + str(inet), flush=True)


if __name__ == '__main__':
    main()
