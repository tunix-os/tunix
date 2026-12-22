#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise guest commands and require actual ACPI-caused QMP power events."""
import argparse
import hashlib
import json
from pathlib import Path
import socket
import shutil
import subprocess
import tempfile
import time
import uefi
import root_image
import pci_group_fixture
from iommu_test import qmp_commands
from qemu_platform import GUEST_MEMORY_MIB, iommu_flags


def run(args, action):
    label = action + ('-uefi' if args.uefi else '-bios') + ('-unsupported' if args.unsupported else '') + ('-root' if args.programs else '')
    if args.programs:
        label += '-' + args.transport
    if args.mixed:
        label += '-mixed'
    args.output.mkdir(parents=True, exist_ok=True)
    serial = args.output / (label + '.serial')
    serial.unlink(missing_ok=True)
    with tempfile.TemporaryDirectory(prefix='tunix-power-') as directory:
        work = Path(directory)
        command = [str(args.qemu), '-machine', 'q35,kernel-irqchip=split', '-accel', 'kvm',
                   '-cpu', args.cpu, '-smp', '2', '-m', str(GUEST_MEMORY_MIB), '-display', 'none', '-nic', 'none',
                   '-monitor', 'none', '-serial', f'file:{serial.resolve()}',
                   '-qmp', f'unix:{work}/qmp,server=on,wait=off', '-no-shutdown',
                   '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0',
                   *iommu_flags('none' if args.unsupported else 'intel'), *uefi.flags(args, work)]
        root_disk = None
        peer_disk = None
        if args.programs:
            root_disk = work / 'root.img'
            command += ['-S', '-qtest', f'unix:{work}/qtest,server=on,wait=off']
            root_image.create(root_disk, args.programs, 'busybox', login='autologin',
                              filesystem=args.root_fs)
            command += ['-device', 'pcie-root-port,id=storageport,bus=pcie.0,addr=5,chassis=5',
                        '-drive', f'file={root_disk},format=raw,if=none,id=data,cache=writeback']
            if args.transport == 'nvme':
                command += ['-device', 'nvme,id=storage,bus=storageport,addr=0,serial=TUNIXPOWER,max_ioqpairs=4,msix_qsize=5',
                            '-device', 'nvme-ns,bus=storage,shared=off,drive=data,nsid=1']
            else:
                command += ['-device', 'ich9-ahci,id=storage,bus=storageport,addr=0',
                            '-device', 'ide-hd,drive=data,bus=storage.0,logical_block_size=512,physical_block_size=4096,werror=report,rerror=report']
            if args.mixed:
                peer_disk = work / 'peer.img'
                peer_disk.write_bytes(bytes(16 * 1024 * 1024))
                command += ['-device', 'pcie-root-port,id=peerport,bus=pcie.0,addr=6,chassis=6',
                            '-drive', f'file={peer_disk},format=raw,if=none,id=peerdata']
                if args.transport == 'nvme':
                    command += ['-device', 'ich9-ahci,id=peer,bus=peerport,addr=0',
                                '-device', 'ide-hd,drive=peerdata,bus=peer.0']
                else:
                    command += ['-device', 'nvme,id=peer,bus=peerport,addr=0,serial=TUNIXPEER,max_ioqpairs=4,msix_qsize=5',
                                '-device', 'nvme-ns,bus=peer,shared=off,drive=peerdata,nsid=1']
        if args.cpu_pm:
            command += ['-overcommit', 'cpu-pm=on']
        record = dict(command=command, image_sha256=hashlib.sha256(args.disk.read_bytes()).hexdigest(), passed=False)
        evidence = args.output / (label + '.json')
        evidence.write_text(json.dumps(record, indent=2) + '\n')
        with (args.output / (label + '.qemu.log')).open('w') as log:
            process = subprocess.Popen(command, stdout=log, stderr=log)
            try:
                if root_disk:
                    fixture = pci_group_fixture.configure(work / 'qtest', True, ports=(5, 6) if args.mixed else (5,))
                    (args.output / (label + '.acs.json')).write_text(json.dumps(fixture, indent=2))
                    qmp_commands(work / 'qmp', [('cont', {})])
                deadline = time.monotonic() + 90
                def transcript():
                    return serial.read_text(errors='replace') if serial.exists() else ''
                def wait_text(marker):
                    while time.monotonic() < deadline:
                        text = transcript()
                        if process.poll() is not None or '[panic]' in text:
                            raise RuntimeError(f'{label}: guest failed; see {serial}')
                        if marker in text:
                            return
                        time.sleep(.05)
                    raise RuntimeError(f'{label}: missing {marker}; see {serial}')
                wait_text('tunix$ ')
                if args.programs and (args.transport == 'nvme' or args.mixed):
                    if 'disk-root: disk executable, devfs, recovery and persistent write passed' not in transcript():
                        raise RuntimeError('missing NVMe disk executable/root qualification')
                if 'power-test: invalid arguments and unprivileged/confined callers rejected' not in transcript():
                    raise RuntimeError('missing power authority checks')
                with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as connection:
                    connection.settimeout(30)
                    connection.connect(str(work / 'qmp'))
                    with connection.makefile('rwb') as stream:
                        if 'QMP' not in json.loads(stream.readline()):
                            raise RuntimeError('bad QMP greeting')
                        events = []
                        def execute(name, arguments=None):
                            stream.write(json.dumps({'execute': name, 'arguments': arguments or {}}).encode() + b'\n')
                            stream.flush()
                            while True:
                                response = json.loads(stream.readline())
                                if 'event' in response:
                                    events.append(response)
                                if 'error' in response:
                                    raise RuntimeError(response)
                                if 'return' in response:
                                    return response['return']
                        execute('qmp_capabilities')
                        events.clear()
                        for key in ([] if action == 'button' else [*action, 'ret']):
                            execute('human-monitor-command', {'command-line': f'sendkey {key} 20'})
                            time.sleep(.08)
                        if action == 'button':
                            execute('system_powerdown')
                            wait_text('init: power button; requesting orderly reboot')
                        if args.unsupported:
                            wait_text(action + ': Operation not supported')
                            if execute('query-status')['status'] != 'running':
                                raise RuntimeError('unsupported operation stopped the guest')
                        else:
                            expected = 'RESET' if action in ('reboot', 'button') else 'SHUTDOWN'
                            while not any(e.get('event') == expected and e.get('data', {}).get('guest') is True for e in events):
                                event = json.loads(stream.readline())
                                if 'event' in event:
                                    events.append(event)
                            phases = ['shutdown: stopping supervised user daemons',
                                      'shutdown: sending TERM to user processes']
                            if root_disk:
                                phases.append('shutdown: sending KILL to remaining user processes')
                            phases += ['shutdown: stopping Tunix services and drivers',
                                       'filesystems frozen and clean; ACPI ']
                            boot_log = transcript()
                            positions = [boot_log.find(phase) for phase in phases]
                            if -1 in positions or positions != sorted(positions):
                                raise RuntimeError('missing or misordered shutdown phases')
                            if args.programs and args.transport == 'nvme' and 'normal shutdown complete; backing retained' not in transcript():
                                raise RuntimeError('missing NVMe controller shutdown completion')
                        record.update(events=events)
                        evidence.write_text(json.dumps(record, indent=2) + '\n')
                # Stop QEMU before inspecting backing; a reboot may already be
                # starting firmware, but the power event was observed above.
                process.terminate()
                process.wait(timeout=5)
                if root_disk:
                    if 'power-test: stopped process retains orphan; persistent data written' not in transcript():
                        raise RuntimeError('missing retained orphan setup')
                    raw = work / 'volume.img'
                    with root_disk.open('rb') as source, raw.open('wb') as output:
                        source.seek(root_image.FIRST)
                        shutil.copyfileobj(source, output)
                    filesystem, clean = root_image.volume_state(raw)
                    if filesystem != args.root_fs or not clean:
                        raise RuntimeError(f'{args.root_fs} root not clean after power event')
                    data = subprocess.run(['debugfs', '-R', 'cat /tmp/power-persist', str(raw)],
                                          check=True, capture_output=True)
                    if data.stdout != b'power persisted\n':
                        raise RuntimeError('persistent bytes differ')
                    if args.logs:
                        captured = subprocess.run(['debugfs', '-R', 'cat /var/log/kernel-00.log', str(raw)],
                                                  check=True, capture_output=True).stdout
                        if f'{filesystem} root active;'.encode() not in captured or len(captured) > 4 * 1024 * 1024:
                            raise RuntimeError('missing or oversized persistent kernel log')
                        record['disk_log_verified'] = True
                    checked = subprocess.run(['e2fsck', '-fn', str(raw)], capture_output=True)
                    (args.output / (label + '.fsck')).write_bytes(checked.stdout + checked.stderr)
                    if checked.returncode:
                        raise RuntimeError(f'{filesystem} consistency check failed')
                    record[f'clean_{filesystem}_persistence'] = True
                    evidence.write_text(json.dumps(record, indent=2) + '\n')
                if peer_disk and any(peer_disk.read_bytes()):
                    raise RuntimeError('unselected peer disk was modified')
                record['passed'] = True
                evidence.write_text(json.dumps(record, indent=2) + '\n')
                print('PASS', label, flush=True)
            finally:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


def main():
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument('--qemu', type=Path, required=True)
    p.add_argument('--disk', type=Path, required=True)
    p.add_argument('--output', type=Path, required=True)
    p.add_argument('--cpu', default='host,migratable=off')
    p.add_argument('--transport', choices=('ahci', 'nvme'), default='ahci')
    p.add_argument('--logs', action='store_true', help='require persistent kernel log in root')
    p.add_argument('--mixed', action='store_true', help='also enroll an unused disk on the other transport')
    p.add_argument('--cpu-pm', action='store_true')
    p.add_argument('--unsupported', action='store_true')
    p.add_argument('--root-fs', choices=root_image.FILESYSTEM_FEATURES,
                   default=root_image.DEFAULT_FILESYSTEM)
    p.add_argument('--programs', type=Path, help='create a fresh root from these guest binaries')
    uefi.arguments(p)
    args = p.parse_args()
    if args.logs and not args.programs:
        p.error('--logs requires --programs')
    if args.mixed and (not args.programs or args.unsupported):
        p.error('--mixed requires a supported disk-root profile')
    for action in (('reboot', 'shutdown') if args.unsupported else ('reboot', 'shutdown', 'button')):
        run(args, action)

if __name__ == '__main__':
    main()
