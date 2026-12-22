# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Measure the Linux guest sender using the same local QEMU e1000e SSH path.

Uses an unprivileged initramfs with host OpenSSH binaries, busybox and the
e1000e module matching --release. No host disk is attached to the guest.
"""
import argparse
import hashlib
import os
from pathlib import Path
import re
import shutil
import socket
import subprocess
import tempfile
import time

from qemu_affinity import Qmp, pin_helpers, pin_vcpus, verify_affinity


def install_binary(root, program):
    path = Path(program)
    linkage = subprocess.run(['ldd', path], capture_output=True, text=True)
    dependencies = linkage.stdout
    if linkage.returncode and 'not a dynamic executable' not in dependencies + linkage.stderr:
        raise RuntimeError(f'cannot inspect {path}: {linkage.stderr}')
    for source in [path, *map(Path, re.findall(r'(/[^\s()]+)', dependencies))]:
        target = root / source.relative_to('/')
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copyfile(source, target)
        target.chmod(0o755)


def build_initrd(work, args):
    root = work / 'root'
    for name in ('dev', 'proc', 'sys', 'tmp', 'run/sshd', 'var/empty', 'root', 'etc/ssh', 'bin'):
        (root / name).mkdir(parents=True, exist_ok=True)
    for program in ('/usr/bin/busybox', '/usr/sbin/sshd', '/usr/lib/openssh/sshd-session',
                    '/usr/lib/openssh/sshd-auth'):
        install_binary(root, program)
    (root / 'bin/sh').symlink_to('/usr/bin/busybox')
    for key in [work / 'identity', root / 'etc/ssh/key']:
        subprocess.run(['ssh-keygen', '-q', '-t', 'ed25519', '-N', '', '-f', key], check=True)
    shutil.copyfile(work / 'identity.pub', root / 'etc/ssh/authorized_keys')
    (root / 'etc/passwd').write_text('root:x:0:0:root:/root:/bin/sh\nsshd:x:74:74:sshd:/var/empty:/bin/sh\n')
    (root / 'etc/group').write_text('root:x:0:\nsshd:x:74:\n')
    (root / 'etc/shadow').write_text('root:*:1:0:99999:7:::\n')
    (root / 'etc/ssh/sshd_config').write_text(
        'HostKey /etc/ssh/key\nUsePAM no\nAuthorizedKeysFile /etc/ssh/authorized_keys\n'
        'PasswordAuthentication no\nPermitRootLogin prohibit-password\nDisableForwarding yes\n')
    init = ['#!/bin/sh', 'set -e', 'B=/usr/bin/busybox', '$B mount -t devtmpfs dev /dev',
            '$B mount -t proc proc /proc', '$B mount -t sysfs sys /sys']
    dependencies = subprocess.check_output(
        ['modprobe', '-S', args.release, '--show-depends', 'e1000e'], text=True)
    decompress = {'.zst': 'zstd', '.xz': 'xz', '.gz': 'gzip'}
    for line in dependencies.splitlines():
        if not line.startswith('insmod '):
            continue
        module = Path(line.split()[1])
        decoder = decompress.get(module.suffix)
        target = root / (module.stem if decoder else module.name)
        if decoder:
            with target.open('wb') as output:
                subprocess.run([decoder, '-dc', module], stdout=output, check=True)
        else:
            shutil.copyfile(module, target)
        init.append('$B insmod /' + target.name)
    init += ['$B ip link set lo up', '$B ip addr add 10.0.2.15/24 dev eth0',
             '$B ip link set eth0 up', '$B ip route add default via 10.0.2.2']
    if args.software_segmentation:
        install_binary(root, '/usr/sbin/ethtool')
        init += ['/usr/sbin/ethtool -K eth0 tso off gso off', '/usr/sbin/ethtool -k eth0']
    init += ['$B truncate -s 268435456 /tmp/bulk', 'exec /usr/sbin/sshd -Def /etc/ssh/sshd_config']
    (root / 'init').write_text('\n'.join(init) + '\n')
    (root / 'init').chmod(0o755)
    image = work / 'initrd'
    with image.open('wb') as out:
        subprocess.run(['bash', '-o', 'pipefail', '-c',
                        'find . -print0 | cpio --quiet --null -o -H newc --owner=0:0'],
                       cwd=root, stdout=out, check=True)
    return image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', required=True, type=Path)
    parser.add_argument('--release', default=os.uname().release)
    parser.add_argument('--qemu', default='build/tools/qemu-build/qemu-system-x86_64')
    parser.add_argument('--vcpu-pins', default='1,2')
    parser.add_argument('--helper-cpus', default='0,8,16,24')
    parser.add_argument('--software-segmentation', action='store_true')
    args = parser.parse_args()
    os.umask(0o022)  # The image must remain traversable after sshd drops privilege.
    with tempfile.TemporaryDirectory(prefix='ssh-linux-') as tmp:
        work = Path(tmp)
        image = build_initrd(work, args)
        with socket.socket() as reservation:
            reservation.bind(('127.0.0.1', 0))
            port = reservation.getsockname()[1]
        serial = work / 'serial'
        serial.touch()
        cmd = ['taskset', '-c', args.helper_cpus, args.qemu, '-machine', 'q35,kernel-irqchip=split',
               '-accel', 'kvm', '-cpu', 'host,migratable=off', '-smp', '2', '-m', '8G', '-S',
               '-qmp', f'unix:{work}/qmp,server=on,wait=off', '-kernel', args.kernel,
               '-initrd', image, '-append', 'console=ttyS0 rdinit=/init panic=-1 net.ifnames=0',
               '-display', 'none', '-serial', f'file:{serial}', '-no-reboot', '-device',
               'amd-iommu,intremap=on,dma-remap=on,xtsup=on', '-device',
               'pcie-root-port,id=nicport,bus=pcie.0,addr=3,chassis=3', '-device',
               'e1000e,bus=nicport,netdev=n,romfile=', '-netdev', f'user,id=n,hostfwd=tcp:127.0.0.1:{port}-:22']
        proc = subprocess.Popen(cmd)
        try:
            qmp = Qmp(work / 'qmp', proc)
            placement = pin_vcpus(qmp, proc, list(map(int, args.vcpu_pins.split(','))),
                                  list(map(int, args.helper_cpus.split(','))))
            qmp.command('cont')
            qmp.close()
            deadline = time.monotonic() + 30
            while 'Server listening' not in serial.read_text(errors='replace'):
                if proc.poll() is not None or time.monotonic() >= deadline:
                    raise RuntimeError(serial.read_text(errors='replace')[-3000:])
                time.sleep(.1)
            pin_helpers(proc, placement)
            for trial in range(3):
                cmd = ['ssh', '-F', '/dev/null', '-n', '-p', str(port), '-i', work / 'identity',
                       '-o', f'UserKnownHostsFile={work}/hosts', '-o', 'StrictHostKeyChecking=accept-new',
                       '-o', 'IdentitiesOnly=yes', '-o', 'BatchMode=yes', '-o', 'Compression=no',
                       '-o', 'ServerAliveInterval=10', '-o', 'ServerAliveCountMax=3',
                       '-c', 'aes128-gcm@openssh.com', 'root@127.0.0.1', '/usr/bin/busybox cat /tmp/bulk']
                count, digest = 0, hashlib.sha256()
                started = time.monotonic()
                with subprocess.Popen(cmd, stdout=subprocess.PIPE) as client:
                    while data := client.stdout.read(1 << 20):
                        count += len(data)
                        digest.update(data)
                    if client.wait() or count != 256 << 20 or digest.hexdigest() != (
                            'a6d72ac7690f53be6ae46ba88506bd97302a093f7108472bd9efc3cefda06484'):
                        raise RuntimeError('invalid SSH transfer')
                print(f'Linux guest sample {trial + 1}: {256 / (time.monotonic() - started):.2f} MiB/s', flush=True)
            print(verify_affinity(proc, placement))
        finally:
            proc.terminate()
            proc.wait()


if __name__ == '__main__':
    main()
