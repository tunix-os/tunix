#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Normal Q35 boot with no test devices: remapping, PS/2 and live SCI evidence."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile
import time

from smoke import LOCAL_QEMU, SGR
from iommu_test import qmp_commands
import uefi
from qemu_platform import GUEST_MEMORY_MIB, iommu_flags


def run(args):
    args.output.mkdir(parents=True, exist_ok=True)
    label = ('uefi' if args.uefi else 'bios') + '-' + args.vendor + '-' + args.profile
    serial = (args.output / (label + '.serial')).resolve()
    serial.unlink(missing_ok=True)
    active = args.vendor != 'none' and args.profile in ('normal', 'fault')
    with tempfile.TemporaryDirectory(prefix='tunix-iommu-boot-') as directory:
        work = Path(directory)
        qmp = work / 'qmp'
        command = [str(LOCAL_QEMU), '-machine', 'q35,kernel-irqchip=split', '-accel', 'kvm',
                   '-cpu', args.cpu, '-smp', str(args.cpus), '-m', args.memory,
                   '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0',
                   '-boot', 'c', '-display', 'none', '-monitor', 'none',
                   '-serial', f'file:{serial}', '-qmp', f'unix:{qmp},server=on,wait=off',
                   '-nic', 'none', '-snapshot', '-no-reboot', '-no-shutdown',
                   *uefi.flags(args, work)]
        if args.cpu_pm:
            command += ['-overcommit', 'cpu-pm=on']
        command += iommu_flags(args.vendor, args.profile != 'unmarked')
        if args.profile == 'unknown':
            command += ['-device', 'edu']
        (args.output / (label + '.command.json')).write_text(json.dumps(command, indent=2) + '\n')
        with (args.output / (label + '.qemu.log')).open('w') as log:
            process = subprocess.Popen(command, stdout=log, stderr=log)
            try:
                deadline = time.monotonic() + 180

                def text():
                    return SGR.sub(b'', serial.read_bytes()).decode(errors='replace') if serial.exists() else ''

                def wait(marker):
                    while time.monotonic() < deadline:
                        transcript = text()
                        if '[panic]' in transcript or 'FAILED' in transcript or process.poll() is not None:
                            raise RuntimeError(f'{label}: guest failed; see {serial}')
                        if marker in transcript:
                            return transcript
                        time.sleep(.05)
                    raise RuntimeError(f'{label}: timeout waiting for {marker!r}; see {serial}')

                transcript = wait('tunix$ ')
                if active:
                    for marker in ['normal runtime ready units=1 DMA=default-deny IRQ=remapped grants=0',
                                   'DMA=active (default-deny) interrupt-remapping=active']:
                        if marker not in transcript:
                            raise RuntimeError(f'{label}: missing activation evidence')
                elif 'DMA=not enabled by tunix interrupt-remapping=not enabled by tunix' not in transcript:
                    raise RuntimeError(f'{label}: unexpected activation')
                if args.profile in ('unmarked', 'unknown', 'hidden-kvm') and 'activation refused:' not in transcript:
                    raise RuntimeError(f'{label}: missing explicit refusal')
                if 'DMA permissions/unmapped/foreign/retired faults verified' in transcript or 'device-user:' in transcript:
                    raise RuntimeError(f'{label}: laboratory tests ran in normal profile')
                # A keyboard command confirms real remapped input after initialization.
                for character in 'echo iommuok\n':
                    key = {' ': 'spc', '\n': 'ret'}.get(character, character)
                    qmp_commands(qmp, [('human-monitor-command', {'command-line': f'sendkey {key} 10'})])
                    time.sleep(.025)
                wait('\niommuok\r\n')
                qmp_commands(qmp, [('system_powerdown', {})])
                wait('fixed power-button event')
                if args.profile == 'fault':
                    qmp_commands(qmp, [('qom-set', {'path': '/machine/peripheral/vi',
                                  'property': 'tunix-fault-overflow', 'value': True})])
                    while time.monotonic() < deadline:
                        transcript = text()
                        if ('normal runtime fault' in transcript and 'overflow=1' in transcript and
                                'unexpected platform traffic; protection and backing retained' in transcript):
                            break
                        if process.poll() is not None:
                            raise RuntimeError('QEMU exited during fault containment')
                        time.sleep(.05)
                    else:
                        raise RuntimeError('missing normal-runtime fault containment')
                print(f'PASS {label}: normal boot, keyboard and SCI; active={active}')
            finally:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--disk', required=True, type=Path)
    parser.add_argument('--output', required=True, type=Path)
    parser.add_argument('--vendor', choices=('amd', 'intel', 'none'), default='amd')
    parser.add_argument('--profile', choices=('normal', 'unmarked', 'unknown', 'hidden-kvm', 'disabled', 'fault'), default='normal')
    parser.add_argument('--memory', default=str(GUEST_MEMORY_MIB))
    parser.add_argument('--cpus', type=int, default=2)
    parser.add_argument('--cpu', default='host,migratable=off')
    parser.add_argument('--cpu-pm', action='store_true')
    uefi.arguments(parser)
    args = parser.parse_args()
    if args.cpus < 1:
        parser.error('--cpus must be positive')
    if args.vendor == 'none' and args.profile != 'normal':
        parser.error('refusal/fault profiles require an IOMMU vendor')
    run(args)
