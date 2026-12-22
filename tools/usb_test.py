#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Bounded xHCI command/DMA/remapped-MSI qualification; not keyboard coverage."""
import argparse
import hashlib
import json
from pathlib import Path
import subprocess
import tempfile
import time

from smoke import LOCAL_QEMU, SGR
from qemu_platform import GUEST_MEMORY_MIB, iommu_flags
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
    uefi.arguments(parser)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    label = args.vendor + ('-uefi' if args.uefi else '-bios') + ('-hub' if args.hub else '')
    serial = (args.output / (label + '.serial')).resolve()
    serial.unlink(missing_ok=True)
    with tempfile.TemporaryDirectory(prefix='tunix-usb-') as directory:
        work = Path(directory)
        # Exercise the last encodable route tier with a real interrupt pipe.
        hub_args = []
        keyboard_port = '1'
        if args.hub:
            for depth in range(5):
                hub_args += ['-device', f'usb-hub,id=hub{depth},bus=usb.0,port={keyboard_port},ports=2']
                keyboard_port += '.1'
        command = [str(args.qemu), '-machine', 'q35,kernel-irqchip=split', '-accel', 'kvm',
                   '-cpu', args.cpu, '-smp', '2', '-m', str(GUEST_MEMORY_MIB),
                   '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0',
                   '-display', 'none', '-monitor', 'none', '-nic', 'none',
                   '-serial', f'file:{serial}', '-snapshot', '-no-reboot', '-no-shutdown',
                   '-device', 'qemu-xhci,id=usb,msi=on,msix=off',
                   *hub_args,
                   '-device', 'usb-kbd,bus=usb.0,port=' + keyboard_port,
                   '-device', 'usb-mouse,bus=usb.0,port=2', *iommu_flags(args.vendor),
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
                while time.monotonic() < deadline:
                    text = SGR.sub(b'', serial.read_bytes()).decode(errors='replace') if serial.exists() else ''
                    if process.poll() is not None or '[panic]' in text or 'FAILED' in text:
                        raise RuntimeError(f'{label}: guest failed; see {serial}')
                    if 'tunix$ ' in text:
                        for marker in ('xhci: controller=0 command completion and remapped IRQ passed',
                                       'DMA=active (default-deny) interrupt-remapping=active',
                                       'vendor=0x627 product=0x1 config-bytes=34 route=' + ('0x11111' if args.hub else '0x0'),
                                       f'root descriptor probe complete devices={7 if args.hub else 2}',
                                       'keyboard interrupt report received port=5 interface=0 bytes=8',
                                       'submitted interrupt retired by Disable Slot port=5'):
                            if marker not in text:
                                raise RuntimeError(f'{label}: missing {marker!r}')
                        evidence['passed'] = True
                        result.write_text(json.dumps(evidence, indent=2) + '\n')
                        print(f'PASS {label}: xHCI DMA/MSI, descriptors, interrupt report, submitted-transfer retirement and slot reuse')
                        break
                    time.sleep(.05)
                else:
                    raise RuntimeError(f'{label}: timeout; see {serial}')
            finally:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


if __name__ == '__main__':
    main()
