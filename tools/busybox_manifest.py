#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""One reviewed applet manifest for embedded aliases and fresh disk images."""
import argparse
import os
from pathlib import Path
import re
import shutil

MANIFEST = Path(__file__).resolve().parents[1] / 'ports/busybox/applets'


def applets():
    names = MANIFEST.read_text().splitlines()
    if (not names or len(names) != len(set(names)) or 'busybox' in names or
            'sh' not in names or any(not re.fullmatch(r'[a-z]+|\[', n) for n in names)):
        raise ValueError('invalid reviewed BusyBox applet manifest')
    return names


def aliases():
    """Native sysctl owns /bin/sysctl; BusyBox retains its compatibility applet."""
    return [name for name in applets() if name != "sysctl"]


def install(program, directory):
    """Only populate a fresh staging directory; refuse every destination conflict."""
    directory = Path(directory)
    names = ['busybox', *aliases()]
    if any(os.path.lexists(directory / name) for name in names):
        raise ValueError('BusyBox installation destination already exists')
    target = directory / 'busybox'
    shutil.copyfile(program, target)
    target.chmod(0o755)  # Never install a setuid/setgid multicall binary.
    for name in names[1:]:
        os.link(target, directory / name)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--header', type=Path, required=True)
    args = parser.parse_args()
    args.header.parent.mkdir(parents=True, exist_ok=True)
    args.header.write_text(''.join('"' + name + '",\n' for name in ['busybox', *aliases()]))


if __name__ == '__main__':
    main()
