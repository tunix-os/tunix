# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Check the actual staged Qt payload, including runtime-loaded plugins."""
import argparse
from pathlib import Path

from target_elf import check_image, check_imports


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('root', type=Path, help='staged ports-root')
    parser.add_argument('fixture', choices=('qt6', 'quickshell'))
    args = parser.parse_args()
    usr = args.root / 'usr'
    programs = (['quickshell'] if args.fixture == 'quickshell'
                else ['qt-core', 'qt-gui', 'qt-javascript', 'qt-quick'])
    images = {usr / 'bin' / name for name in programs}
    images.add(usr / 'plugins/platforms/libqwayland.so')
    if args.fixture == 'quickshell':
        images.add(usr / 'qml/Tunix/System/libTunixSystem.so')
    for pattern in ('lib/libQt6*.so.*', 'plugins/**/*.so', 'qml/**/*.so'):
        images.update(path for path in usr.glob(pattern) if not path.is_symlink())
    for path in sorted(images):
        check_image(path)
    check_imports(usr / 'lib/libQt6Core.so.6',
                  ['pthread_create', 'tunix_wait32', 'tunix_wake32', 'epoll_wait'])
    check_imports(usr / 'lib/libQt6DBus.so.6',
                  ['dbus_bus_get_private', 'dbus_connection_set_watch_functions',
                   'dbus_connection_send_with_reply', 'dbus_watch_handle'])
    check_imports(usr / 'lib/libQt6Network.so.6',
                  ['tunix_network_management', 'connect', 'getaddrinfo'])
    check_imports(usr / 'lib/libQt6Qml.so.6',
                  ['tunix_jit_available', 'tunix_jit_allocate', 'tunix_jit_publish'])
    print(f'PASS: {len(images)} Qt ELF images and native thread, bus, network and JIT imports')


if __name__ == '__main__':
    main()
