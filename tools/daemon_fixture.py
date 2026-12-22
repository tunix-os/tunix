# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Stage runit and Cronie and verify them in the ordinary disk boot profile."""
import argparse
from pathlib import Path
import re
import subprocess
import sys
import tempfile

from httpget_fixture import guest_command
import root_image


def exercise(qmp, serial):
    output = guest_command(qmp, serial, 'sh /tmp/qualify-daemons',
                           '\nrunit restart, Cronie credentials and clock steps passed\r\n')
    if 'installed timezone data passed' not in output:
        raise RuntimeError('installed timezone data probe did not pass: ' + output)
    processes = {int(pid): (int(parent), name.rsplit('/', 1)[-1])
                 for pid, parent, name in
                 re.findall(r'^\s*(\d+)\s+(\d+)\s+(\S+)\s*$', output, re.MULTILINE)}
    sntp = re.search(r'^run: sntp: \(pid (\d+)\)', output, re.MULTILINE)
    if sntp is None:
        raise RuntimeError('packaged SNTP service did not start: ' + output)
    supervisor, name = processes.get(int(sntp[1]), (0, ''))
    directory, supervisor_name = processes.get(supervisor, (0, ''))
    if name != 'sntp' or supervisor_name != 'runsv' or processes.get(directory) != (1, 'runsvdir'):
        raise RuntimeError('SNTP did not launch through runit: ' + output)
    ages = re.findall(r'run: (?:crond|log): \(pid \d+\) (\d+)s', output)
    if len(ages) < 4 or max(map(int, ages)) > 150:
        raise RuntimeError('runit age changed with UTC: ' + output)
    print('PASS: SNTP supervised by runit, runit restart, Cronie credentials and clock steps')


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--sdk', type=Path, required=True)
    parser.add_argument('--uefi', action='store_true')
    parser.add_argument('--vendor', choices=('amd', 'intel'), required=True)
    parser.add_argument('--transport', choices=('ahci', 'nvme'), required=True)
    args = parser.parse_args()
    boot = args.build_dir / 'busybox-root'
    with tempfile.TemporaryDirectory(prefix='daemons-', dir=args.build_dir) as tmp:
        work = Path(tmp)
        probe = work / 'daemon-probe'
        subprocess.run([args.sdk / 'bin/x86_64-unknown-tunix-cc', '-Wall', '-Wextra', '-Werror',
                        'tests/ports/daemons/probe.c', '-o', probe], check=True)
        subprocess.run([sys.executable, 'tools/ports.py', 'stage',
                        '--port', 'cronie', '--port', 'tzdata',
                        '--build-dir', work, '--sdk', args.sdk], check=True, close_fds=False)
        # A persisted marker models a disk previously booted with Cronie.
        marker = work / 'stale-marker'
        marker.touch()
        startup = work / 'startup-tab'
        startup.write_text('@reboot root echo startup >>/root/cron-startup\n')
        root = work / 'root.img'
        root_image.create(root, boot / 'userspace', 'busybox', login='autologin',
                          size_mb=256, packages=work / 'ports-root',
                          fixture_files=[(probe, 'usr/bin/daemon-probe'),
                                         (marker, 'run/cron.reboot', 0o600),
                                         (startup, 'etc/cron.d/startup', 0o644),
                                         ('tests/ports/daemons/qualify.sh', 'tmp/qualify-daemons')])
        subprocess.run([sys.executable, 'tools/ahci_test.py', '--profile', 'root', '--shell',
                        '--shell-kind', 'busybox', '--one-disk', '--daemons',
                        '--vendor', args.vendor, '--transport', args.transport,
                        '--executables', boot / 'userspace', '--root-source', root,
                        '--disk', boot / ('images/tunix-uefi.img' if args.uefi else 'images/tunix.img'),
                        '--output', boot / ('daemon-uefi-results' if args.uefi else 'daemon-results'),
                        *(['--uefi'] if args.uefi else [])], check=True)


if __name__ == '__main__':
    main()
