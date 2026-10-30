#!/usr/bin/env python3
"""Exercise guest commands and require actual ACPI-caused QMP power events."""
import argparse
import hashlib
import json
from pathlib import Path
import socket
import shutil
import struct
import subprocess
import tempfile
import time
import uefi
import root_image
import pci_group_fixture
from iommu_test import qmp_commands
from qemu_platform import iommu_flags


def run(args, action):
    label = action + ('-uefi' if args.uefi else '-bios') + ('-unsupported' if args.unsupported else '') + ('-root' if args.programs else '')
    args.output.mkdir(parents=True, exist_ok=True)
    serial = args.output / (label + '.serial')
    serial.unlink(missing_ok=True)
    with tempfile.TemporaryDirectory(prefix='tunix-power-') as directory:
        work = Path(directory)
        command = [str(args.qemu), '-machine', 'q35,kernel-irqchip=split', '-accel', 'kvm',
                   '-cpu', args.cpu, '-smp', '2', '-m', '1G', '-display', 'none', '-nic', 'none',
                   '-monitor', 'none', '-serial', f'file:{serial.resolve()}',
                   '-qmp', f'unix:{work}/qmp,server=on,wait=off', '-no-shutdown',
                   '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0',
                   *iommu_flags('none' if args.unsupported else 'intel'), *uefi.flags(args, work)]
        root_disk = None
        if args.programs:
            root_disk = work / 'root.img'
            command += ['-S', '-qtest', f'unix:{work}/qtest,server=on,wait=off']
            root_image.create(root_disk, args.programs, 'busybox')
            command += ['-device', 'pcie-root-port,id=storageport,bus=pcie.0,addr=5,chassis=5',
                        '-device', 'ich9-ahci,id=storage,bus=storageport,addr=0',
                        '-drive', f'file={root_disk},format=raw,if=none,id=data,cache=writeback',
                        '-device', 'ide-hd,drive=data,bus=storage.0,logical_block_size=512,physical_block_size=4096,werror=report,rerror=report']
        if args.cpu_pm:
            command += ['-overcommit', 'cpu-pm=on']
        record = dict(command=command, image_sha256=hashlib.sha256(args.disk.read_bytes()).hexdigest(), passed=False)
        evidence = args.output / (label + '.json')
        evidence.write_text(json.dumps(record, indent=2) + '\n')
        with (args.output / (label + '.qemu.log')).open('w') as log:
            process = subprocess.Popen(command, stdout=log, stderr=log)
            try:
                if root_disk:
                    fixture = pci_group_fixture.configure(work / 'qtest', True, ports=(5,))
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
                        for key in [*action, 'ret']:
                            execute('human-monitor-command', {'command-line': f'sendkey {key} 20'})
                            time.sleep(.08)
                        if args.unsupported:
                            wait_text(action + ': Operation not supported')
                            if execute('query-status')['status'] != 'running':
                                raise RuntimeError('unsupported operation stopped the guest')
                        else:
                            expected = 'RESET' if action == 'reboot' else 'SHUTDOWN'
                            while not any(e.get('event') == expected and e.get('data', {}).get('guest') is True for e in events):
                                event = json.loads(stream.readline())
                                if 'event' in event:
                                    events.append(event)
                            if 'filesystems frozen and clean; ACPI ' not in transcript():
                                raise RuntimeError('missing filesystem/ACPI transition marker')
                        record.update(events=events)
                        evidence.write_text(json.dumps(record, indent=2) + '\n')
                # Stop QEMU before inspecting backing; a reboot may already be
                # starting firmware, but the power event was observed above.
                process.terminate()
                process.wait(timeout=5)
                if root_disk:
                    if 'power-test: retained orphan refused; persistent data written' not in transcript():
                        raise RuntimeError('missing orphan/refusal checks')
                    raw = work / 'volume.img'
                    with root_disk.open('rb') as source, raw.open('wb') as output:
                        source.seek(root_image.FIRST)
                        shutil.copyfileobj(source, output)
                    with raw.open('rb') as source:
                        source.seek(1024 + 58)
                        if struct.unpack('<H', source.read(2))[0] != 1:
                            raise RuntimeError('ext2 not marked clean')
                    data = subprocess.run(['debugfs', '-R', 'cat /tmp/power-persist', str(raw)],
                                          check=True, capture_output=True)
                    if data.stdout != b'power persisted\n':
                        raise RuntimeError('persistent bytes differ')
                    checked = subprocess.run(['e2fsck', '-fn', str(raw)], capture_output=True)
                    (args.output / (label + '.fsck')).write_bytes(checked.stdout + checked.stderr)
                    if checked.returncode:
                        raise RuntimeError('ext2 consistency check failed')
                    record['clean_ext2_persistence'] = True
                    evidence.write_text(json.dumps(record, indent=2) + '\n')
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
    p.add_argument('--cpu-pm', action='store_true')
    p.add_argument('--unsupported', action='store_true')
    p.add_argument('--programs', type=Path, help='create a fresh ext2 root from these guest binaries')
    uefi.arguments(p)
    args = p.parse_args()
    for action in ('reboot', 'shutdown'):
        run(args, action)

if __name__ == '__main__':
    main()
