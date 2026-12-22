#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Run BusyBox on a disposable disk root; normal image installation is unchanged."""
import argparse
from pathlib import Path
import shutil
import subprocess
import tempfile
import root_image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, required=True)
    parser.add_argument('--busybox', type=Path, required=True)
    parser.add_argument('--vendor', choices=('amd', 'intel'), default='amd')
    args = parser.parse_args()
    root = Path(__file__).resolve().parent.parent
    build = args.build_dir.resolve()
    output = build / 'busybox-results'
    output.mkdir(exist_ok=True)
    wrapper = ['python3', str(root / 'tools/native-cc.py'), '--build-dir', str(build)]
    subprocess.run(wrapper + ['-Dmain=tunix_pattern_test', '-c', str(root / 'tests/libc_pattern_test.c'),
                              '-o', str(output / 'pattern.o')], check=True)
    subprocess.run(wrapper + [str(root / 'tests/busybox_guest.c'), str(output / 'pattern.o'),
                              '-o', str(output / 'guest.elf')], check=True)
    subprocess.run(wrapper + [str(root / 'tests/terminal_mode_job.c'),
                              '-o', str(output / 'mode-job.elf')], check=True)
    with tempfile.TemporaryDirectory(prefix='fixture-', dir=output) as temporary:
        temporary = Path(temporary)
        image = temporary / 'root.img'
        root_image.create(image, build / 'userspace', login='autologin')
        volume = temporary / 'volume'
        with image.open('rb') as source, volume.open('wb') as target:
            source.seek(root_image.FIRST)
            shutil.copyfileobj(source, target)
        files = [(output / 'mode-job.elf', '/bin/mode-job', '0100755'),
                 (build / 'userspace/root-demo.elf', '/bin/root-demo-original', '0100755'),
                 (output / 'guest.elf', '/bin/root-demo', '0100755'),
                 (args.busybox.resolve(), '/bin/busybox', '0100755'),
                 (root / 'tests/busybox_shell.sh', '/etc/busybox-tests', '0100644')]
        commands = ['rm /bin/root-demo']
        for source, destination, mode in files:
            commands += [f'write "{source}" {destination}', f'set_inode_field {destination} mode {mode}',
                         f'set_inode_field {destination} uid 0', f'set_inode_field {destination} gid 0']
        for applet in (root / 'ports/busybox/applets').read_text().splitlines():
            commands.append(f'symlink /bin/{applet} busybox')
        batch = temporary / 'debugfs.commands'
        batch.write_text('\n'.join(commands) + '\n')
        subprocess.run(['debugfs', '-w', '-f', str(batch), str(volume)], check=True)
        subprocess.run(['e2fsck', '-fn', str(volume)], check=True)
        with image.open('r+b') as target, volume.open('rb') as source:
            target.seek(root_image.FIRST)
            shutil.copyfileobj(source, target)
        subprocess.run(['python3', str(root / 'tools/ahci_test.py'), '--profile', 'root', '--one-disk', '--busybox-input',
                        '--vendor', args.vendor, '--executables', str(build / 'userspace'),
                        '--root-source', str(image), '--disk', str(build / 'images/tunix.img'),
                        '--output', str(output)], check=True)
        serial = (output / f'bios-{args.vendor}-root-one-disk.serial').read_text()
        assert 'busybox-suite: native ash commands, files, pipes, scripts, waits and signals passed' in serial
        assert 'busybox-suite: unprivileged filesystem denial passed' in serial
        assert 'busybox-suite: interactive canonical input passed' in serial
        assert '\nshell-input\n' in serial.replace('\r', '')
        assert 'busybox-suite: FAILED' not in serial
        assert "job control turned off" not in serial
        assert 'mode-job: foreground modes restored' in serial
        assert 'job-input' in serial
        assert '\npty-shell-ready\n' in serial.replace('\r', '')
        assert '\npty-console-restored\n' in serial.replace('\r', '')
    print('PASS: native BusyBox/ash on disposable disk root')


if __name__ == '__main__':
    main()
