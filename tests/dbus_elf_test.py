# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Check the binary contracts that the D-Bus and device fixtures rely on."""
import argparse
from pathlib import Path

from target_elf import check_image, check_imports


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('root', type=Path, help='staged ports-root')
    parser.add_argument('--transport-only', action='store_true',
                        help='benchmark profile without desktop dependencies')
    args = parser.parse_args()
    usr = args.root / 'usr'
    # EXTERNAL and SCM_RIGHTS need the local socket features. Sparse
    # descriptor closure must also work in the launcher and activation path.
    required = {
        'lib/libdbus-1.so.3': ['close_range', 'setsockopt', 'getsockopt', 'sendmsg', 'recvmsg'],
        'bin/dbus-daemon': ['epoll_ctl', 'epoll_wait', 'setgroups', 'setgid', 'setuid'],
    }
    if not args.transport_only:
        required.update({
            'lib/libgio-2.0.so.0': ['getsockopt', 'sendmsg', 'recvmsg'],
            'lib/libudev.so.1': ['tunix_device_snapshot', 'tunix_device_watch', 'tunix_device_lookup'],
            'libexec/udisks2/udisksd': ['setgroups', 'setresuid', 'setresgid', 'g_bus_get_sync',
                                        'tunix_device_watch', 'tunix_mount_control'],
        })
    images = set(usr.glob('bin/dbus-*'))
    for name, symbols in required.items():
        images.add(usr / name)
        check_imports(usr / name, symbols)
    for path in sorted(images):
        check_image(path)
    print(f'PASS: {len(images)} D-Bus ELF images and native imports')


if __name__ == '__main__':
    main()
