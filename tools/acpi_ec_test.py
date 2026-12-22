#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Real EC port transactions and GPE query AML in the bounded QEMU fixture."""
import argparse
import json
from pathlib import Path
import subprocess
import tempfile
import time
from smoke import LOCAL_QEMU, SGR
from iommu_test import qmp_commands
from qemu_platform import GUEST_MEMORY_MIB, iommu_flags
import uefi


def run(args, early, global_lock, stuck=False):
    label = ('uefi' if args.uefi else 'bios') + f'-early{early}-glk{global_lock}-stuck{int(stuck)}'
    args.output.mkdir(parents=True, exist_ok=True)
    serial = (args.output / (label + '.serial')).resolve()
    serial.unlink(missing_ok=True)
    observations = {}
    repeats = 65 if early and global_lock else 1
    with tempfile.TemporaryDirectory(prefix='tunix-ec-') as work:
        qmp = Path(work) / 'qmp'
        command = [str(LOCAL_QEMU), '-machine', 'q35,kernel-irqchip=split', '-accel', 'kvm',
                   '-cpu', 'host,migratable=off', '-smp', '2', '-m', str(GUEST_MEMORY_MIB), '-display', 'none',
                   '-serial', f'file:{serial}', '-monitor', 'none', '-nic', 'none',
                   '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0',
                   '-boot', 'c', '-snapshot', '-no-reboot', '-no-shutdown',
                   '-qmp', f'unix:{qmp},server=on,wait=off',
                   '-device', f'tunix-ec,id=ec0,query-repeat={repeats},ecdt={"on" if early else "off"},global-lock={"on" if global_lock else "off"},stuck={"on" if stuck else "off"}',
                   *iommu_flags(args.vendor), *uefi.flags(args, work)]
        (args.output / (label + '.command.json')).write_text(json.dumps(command, indent=2) + '\n')
        with (args.output / (label + '.qemu.log')).open('w') as log:
            p = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log)
            try:
                deadline = time.monotonic() + 60
                injected = False
                while time.monotonic() < deadline:
                    text = SGR.sub(b'', serial.read_bytes()).decode(errors='replace') if serial.exists() else ''
                    panic = text.find('[panic]')
                    # Expected fail-stop evidence is a complete serial record.
                    if (panic >= 0 and '\n' in text[panic:]) or 'FAILED' in text:
                        if stuck and 'initialization failed; firmware state retained' in text and 'ring 3 ready' not in text:
                            print('PASS', label, 'timed-out EC refuses boot with state retained', flush=True)
                            return
                        raise RuntimeError('EC guest failure: ' + text[-1200:])
                    if not stuck and not injected and 'keytest: ready>' in text:
                        if 'acpi-ec: controller ready' not in text or 'interrupt-remapping=active' not in text:
                            raise RuntimeError('missing EC/remapper evidence')
                        observations['before'] = qmp_commands(qmp, [('qom-get', {'path': '/machine/peripheral/ec0', 'property': prop}) for prop in ['value', 'reads', 'errors', 'region-ready']])
                        value, reads, errors, ready = observations['before']
                        if value != 0x12345678 or reads < 4 or errors or ready != 1:
                            raise RuntimeError('EC _REG/_INI transaction mismatch: ' + repr(observations))
                        qmp_commands(qmp, [('qom-set', {'path': '/machine/peripheral/ec0', 'property': 'query', 'value': 0x42})])
                        injected = True
                    if injected and text.count('acpi-ec: query _Q42 completed') >= repeats:
                        observations['after'] = qmp_commands(qmp, [('qom-get', {'path': '/machine/peripheral/ec0', 'property': prop}) for prop in ['value', 'reads', 'errors']])
                        if observations['after'][0] != 0x87654321 or observations['after'][2]:
                            raise RuntimeError('EC query AML did not update actual controller bytes')
                        print('PASS', label, 'EC _REG/_INI and remapped SCI/GPE _Q42 transactions', flush=True)
                        return
                    if p.poll() is not None:
                        raise RuntimeError('QEMU exited; inspect ' + str(args.output / (label + '.qemu.log')))
                    time.sleep(.02)
                raise RuntimeError('EC fixture timeout: ' + text[-1200:])
            finally:
                p.terminate()
                try: p.wait(timeout=5)
                except subprocess.TimeoutExpired: p.kill(); p.wait()
                (args.output / (label + '.readbacks.json')).write_text(json.dumps(observations, indent=2) + '\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--vendor', choices=['amd', 'intel'], default='amd')
    uefi.arguments(parser)
    args = parser.parse_args()
    for early, glk, stuck in [(0, 0, False), (0, 1, False), (1, 0, False), (1, 1, False), (1, 0, True)]:
        run(args, early, glk, stuck)
