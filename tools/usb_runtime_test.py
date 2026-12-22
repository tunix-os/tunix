#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Persistent USB report delivery and generation changes across hot-unplug/replug."""
import argparse
import hashlib
import json
import re
from pathlib import Path
import subprocess
import tempfile
import time

from smoke import LOCAL_QEMU, SGR
from qemu_platform import GUEST_MEMORY_MIB, iommu_flags
from iommu_test import qmp_commands
import uefi


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--vendor', choices=('intel', 'amd'), required=True)
    parser.add_argument('--qemu', type=Path, default=LOCAL_QEMU)
    parser.add_argument('--cpu', default='host,migratable=off')
    parser.add_argument('--cpu-pm', action='store_true')
    parser.add_argument('--hub', action='store_true')
    parser.add_argument('--ps2', action='store_true')
    uefi.arguments(parser)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    label = ('mixed-' if args.ps2 else 'runtime-') + args.vendor + ('-uefi' if args.uefi else '-bios') + ('-hub' if args.hub else '')
    serial = (args.output / (label + '.serial')).resolve()
    serial.unlink(missing_ok=True)
    with tempfile.TemporaryDirectory(prefix='tunix-usb-') as directory:
        work = Path(directory)
        command = [str(args.qemu), '-machine', 'q35,kernel-irqchip=split' + ('' if args.ps2 else ',i8042=off'), '-accel', 'kvm',
                   '-cpu', args.cpu, '-smp', '2', '-m', str(GUEST_MEMORY_MIB),
                   '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0',
                   '-display', 'none', '-monitor', 'none', '-nic', 'none',
                   '-serial', f'file:{serial}', '-qmp', f'unix:{work}/qmp,server=on,wait=off', '-snapshot', '-no-reboot', '-no-shutdown',
                   '-device', 'qemu-xhci,id=usb,msi=on,msix=off',
                   *(['-device', 'usb-hub,id=hub,bus=usb.0,port=1,ports=4'] if args.hub else []),
                   '-device', 'usb-kbd,id=keys,bus=usb.0,port=' + ('1.1' if args.hub else '1'),
                   '-device', 'usb-mouse,id=mouse,bus=usb.0,port=2', *iommu_flags(args.vendor),
                   *uefi.flags(args, work)]
        if args.cpu_pm:
            command += ['-overcommit', 'cpu-pm=on']
        evidence = dict(command=command,
                        image_sha256=hashlib.sha256(args.disk.read_bytes()).hexdigest(), passed=False)
        result = args.output / (label + '.json')
        result.write_text(json.dumps(evidence, indent=2) + '\n')
        with (args.output / (label + '.qemu.log')).open('w') as log:
            process = subprocess.Popen(command, stdout=log, stderr=log)
            try:
                deadline = time.monotonic() + 120
                def text():
                    return SGR.sub(b'', serial.read_bytes()).decode(errors='replace') if serial.exists() else ''

                def wait(predicate):
                    while time.monotonic() < deadline:
                        transcript = text()
                        if process.poll() is not None or '[panic]' in transcript or 'controller contained' in transcript:
                            raise RuntimeError(f'{label}: guest failed; see {serial}')
                        if predicate(transcript): return transcript
                        time.sleep(.02)
                    raise RuntimeError(f'{label}: timeout; see {serial}')

                def generations(transcript):
                    return [int(n) for n in re.findall(
                        r'interface ready index=\d+ generation=(\d+) port=5 route=0x[01] protocol=1', transcript)]

                transcript = wait(lambda t: 'tunix$ ' in t and 'controller worker ready' in t and 'input: signed USB report consumer ready' in t)
                initial = generations(transcript)
                if len(initial) != 1: raise RuntimeError('missing unique keyboard generation')
                qmp = work / 'qmp'
                def key(code):
                    qmp_commands(qmp, [('human-monitor-command', {'command-line': f'sendkey {code} 20'})])
                    time.sleep(.05)

                def inventory():
                    start = len(text())
                    key('ctrl-u')
                    for code in ['l','s','u','s','b','spc','minus','minus','j','s','o','n','ret']:
                        key(code)
                    transcript = wait(lambda t: ']}\n' in t[start:].replace('\r', '') or
                                      ']}\r\n' in t[start:])
                    candidates = re.findall(r'\{"version":1,"scope":"managed-xhci".*?\]\}',
                                            transcript[start:])
                    if len(candidates) != 1:
                        raise RuntimeError('missing unique lsusb JSON snapshot')
                    value = json.loads(candidates[0])
                    if value['status'] != 'complete' or value['total'] != (3 if args.hub else 2):
                        raise RuntimeError('incomplete managed USB inventory')
                    if args.hub and not any(r['flags'] & 4 for r in value['records']):
                        raise RuntimeError('hub missing from general USB inventory')
                    return value

                first_inventory = inventory()
                # Removing another device must not close the still-connected
                # keyboard on this controller. Do this after the generation
                # checks below so their retirement counters remain meaningful.
                for round in range(3):
                    generation = generations(text())[-1]
                    marker = f'report generation={generation} bytes=8 '
                    before = text().count(marker)
                    consumer = f'input-test: report generation={generation} bytes=8'
                    consumed = text().count(consumer)
                    qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey a 30'})])
                    wait(lambda t: t.count(marker) > before and t.count(consumer) > consumed)
                    old = len(generations(text()))
                    qmp_commands(qmp, [('device_del', {'id': 'keys'})])
                    wait(lambda t: t.count('slot retired controller=0') >= round + 1 and
                         f'input-test: stale generation={generation} rejected' in t)
                    qmp_commands(qmp, [('device_add', {'driver': 'usb-kbd', 'id': 'keys',
                        'bus': 'usb.0', 'port': '1.1' if args.hub else '1'})])
                    transcript = wait(lambda t: len(generations(t)) == old + 1)
                    if generations(transcript)[-1] <= generation:
                        raise RuntimeError('reused stale keyboard generation')
                # No emulated PS/2 controller exists in this VM. Shell command
                # execution therefore requires the USB -> signed HID -> private
                # shared input link -> terminal discipline path.
                key('ctrl-u')
                for code in ['e','c','h','o','spc','u','s','b','minus','o','k','ret']:
                    key(code)
                wait(lambda t: '\nusb-ok\r\n' in t or '\nusb-ok\n' in t)
                wait(lambda t: 'input-test: LED completion generation=' in t)
                last_inventory = inventory()
                def keyboard_id(value):
                    rows = [r for r in value['records'] if r['root_port'] == 5 and
                            r['route'] == (1 if args.hub else 0)]
                    if len(rows) != 1: raise RuntimeError('ambiguous keyboard observation')
                    return rows[0]['identity']
                if keyboard_id(last_inventory) <= keyboard_id(first_inventory):
                    raise RuntimeError('USB observation identity reused after slot retirement')
                evidence['inventory_before'] = first_inventory
                evidence['inventory_after'] = last_inventory
                evidence['usb_only_shell'] = not args.ps2
                if args.ps2:
                    qmp_commands(qmp, [('device_del', {'id': 'keys'})])
                    wait(lambda t: t.count('slot retired controller=0') >= 4)
                    for code in ['e','c','h','o','spc','p','s','2','minus','o','k','ret']:
                        key(code)
                    wait(lambda t: '\nps2-ok\r\n' in t or '\nps2-ok\n' in t)
                    evidence['ps2_shared_service_shell'] = True
                retired = text().count('slot retired controller=0')
                qmp_commands(qmp, [('device_del', {'id': 'mouse'})])
                wait(lambda t: t.count('slot retired controller=0') > retired)
                key('ctrl-u')
                for code in ['e','c','h','o','spc','m','o','u','s','e','minus','g','o','n','e','ret']:
                    key(code)
                wait(lambda t: '\nmouse-gone\r\n' in t or '\nmouse-gone\n' in t)
                evidence['unrelated_mouse_removal'] = True
                evidence['generations'] = generations(text())
                evidence['passed'] = True
                result.write_text(json.dumps(evidence, indent=2) + '\n')
                print(f'PASS {label}: IRQ reports and three unplug/replug generations')
            finally:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


if __name__ == '__main__':
    main()
