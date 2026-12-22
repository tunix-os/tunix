# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Install the Tunix supervisor and the two upstream bus policies."""
from pathlib import Path
import shutil
import sys

root = Path(sys.argv[1])
# A system service needing privilege has a dedicated runit job, identity
# and native policy. Never install a setuid D-Bus launcher.
(root / 'usr/libexec/dbus-daemon-launch-helper').unlink()
for name in ('run', 'log/run'):
    dest = root / 'etc/sv/dbus' / name
    dest.parent.mkdir(parents=True, exist_ok=True)
    shutil.copyfile(Path(__file__).with_name('service') / name, dest)
    dest.chmod(0o755)
(root / 'etc/service').mkdir(exist_ok=True)
(root / 'etc/service/dbus').symlink_to('../sv/dbus')
for script, name, mode in (('session', 'dbus-user-session', 0o644),
                           ('session-run', 'dbus-session-run', 0o755)):
    dest = root / 'usr/libexec' / name
    shutil.copyfile(Path(__file__).with_name('service') / script, dest)
    dest.chmod(mode)
