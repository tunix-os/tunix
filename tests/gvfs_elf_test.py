# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Check the native paths in the staged desktop file services, without executing them."""
import argparse
from pathlib import Path

from target_elf import check_image, check_imports


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('root', type=Path, help='staged ports-root')
    usr = parser.parse_args().root / 'usr'

    # GLib can quietly select portable fallbacks when a cross probe changes.
    # Check the actual ELF dependencies as well as the in-guest behavior.
    required = {
        'lib/libglib-2.0.so.0': ['eventfd', 'ppoll', 'pthread_create', 'pthread_cond_wait',
                                 'pthread_mutex_lock', 'posix_spawn'],
        'lib/libgio-2.0.so.0': ['tunix_mount_control', 'inotify_init1', 'inotify_add_watch',
                                'getaddrinfo', 'sendmsg', 'recvmsg'],
        'lib/libgvfsdaemon.so': ['socketpair'],
        'lib/gio/modules/libgvfsdbus.so': ['tunix_mount_control', 'tunix_device_from_fd'],
        'lib/gio/modules/libgiotunixvolumes.so': ['tunix_device_snapshot', 'tunix_device_watch',
                                                 'tunix_mount_control', 'g_dbus_connection_call'],
        'lib/gio/modules/libdconfsettings.so': ['g_dbus_connection_call'],
        'libexec/gvfsd-computer': ['g_volume_monitor_get'],
        'libexec/gvfsd-trash': ['inotify_init1', 'inotify_add_watch', 'g_file_monitor_directory'],
        'lib/libfuse3.so.4': ['tunix_userfs'],
        'libexec/gvfsd-fuse': ['fuse_mount', 'fuse_loop'],
        'libexec/gvfsd-sftp': ['g_spawn_sync'],
        'bin/sshfs': ['fuse_mount'],
        'libexec/gvfsd-archive': ['archive_read_open2', 'archive_read_set_seek_callback'],
    }
    for name, symbols in required.items():
        check_imports(usr / name, symbols)
    images = set(required) | {
        'bin/gio', 'bin/gsettings', 'bin/gio-querymodules', 'bin/xdg-user-dirs-update',
        'bin/update-desktop-database', 'bin/dconf', 'libexec/dconf-service', 'libexec/gvfsd',
        'libexec/gvfsd-metadata', 'libexec/gvfsd-recent', 'lib/libgvfscommon.so',
        'lib/libarchive.so.13', 'lib/libdconf.so.1',
    }
    for name in sorted(images):
        check_image(usr / name)
    print(f'PASS: {len(images)} desktop file service ELF images and native imports')


if __name__ == '__main__':
    main()
