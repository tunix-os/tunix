#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Kernel allocation of a reset, unassigned second PCI segment (no host writes)."""
from qemu_platform import GUEST_MEMORY_MIB
import argparse
import json
from pathlib import Path
import socket
import subprocess
import tempfile
import time
from smoke import LOCAL_QEMU, SGR
from iommu_test import qmp_commands
import uefi


def qtest(path, commands):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(3)
        deadline = time.monotonic() + 5
        while True:
            try:
                sock.connect(str(path))
                break
            except (FileNotFoundError, ConnectionRefusedError):
                if time.monotonic() >= deadline:
                    raise RuntimeError('qtest socket unavailable')
                time.sleep(.02)
        with sock.makefile('rwb') as stream:
            results = []
            for command in commands:
                stream.write((command + '\n').encode())
                stream.flush()
                reply = stream.readline().decode().split()
                if not reply or reply[0] != 'OK':
                    raise RuntimeError('qtest failed: ' + repr(reply))
                results.append(int(reply[1], 0) if len(reply) == 2 else None)
            return results


def run(args, refusal):
    label = f'{"uefi" if args.uefi else "bios"}-{args.vendor}-{refusal}'
    args.output.mkdir(parents=True, exist_ok=True)
    serial = (args.output / (label + '.serial')).resolve()
    serial.unlink(missing_ok=True)
    readbacks = {}
    with tempfile.TemporaryDirectory(prefix='tunix-pci-allocation-') as work:
        qmp, control = Path(work) / 'qmp', Path(work) / 'qtest'
        model = 'intel-iommu,intremap=on' if args.vendor == 'intel' else 'amd-iommu,dma-remap=on,intremap=on,xtsup=on,device-iotlb=off'
        command = [str(LOCAL_QEMU), '-machine', 'q35,kernel-irqchip=split', '-accel', 'kvm',
                   '-cpu', 'host,migratable=off', '-smp', '2', '-m', str(GUEST_MEMORY_MIB), '-display', 'none',
                   '-serial', f'file:{serial}', '-monitor', 'none', '-nic', 'none', '-S',
                   '-qmp', f'unix:{qmp},server=on,wait=off',
                   '-qtest', f'unix:{control},server=on,wait=off',
                   '-qtest-log', str((args.output / (label + '.qtest.log')).resolve()),
                   '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0',
                   '-snapshot', '-no-reboot', '-no-shutdown',
                   '-device', model + ',tunix-split-devfn=24,tunix-secondary-segment=on',
                   '-device', 'pcie-root-port,id=rp1,bus=tunix-pcie.1,addr=3,chassis=1',
                   '-device', 'edu,id=edu0,bus=rp1,addr=0',
                   '-fw_cfg', 'name=opt/tunix/pci-allocation,string=' + ('invalid' if refusal == 'profile' else 'segment1-edu-v1'),
                   *uefi.flags(args, work)]
        if refusal == 'unknown':
            command += ['-device', 'pcie-root-port,id=unknown,bus=tunix-pcie.1,addr=4,chassis=2']
        if refusal == 'downstream':
            command = [part.replace('edu,id=edu0,bus=rp1,addr=0',
                                    'edu,id=edu0,bus=rp1,addr=0,multifunction=on') for part in command]
            command += ['-device', 'edu,id=unexpected,bus=rp1,addr=0.1']
        (args.output / (label + '.command.json')).write_text(json.dumps(command, indent=2) + '\n')
        with (args.output / (label + '.qemu.log')).open('w') as log:
            p = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log)
            try:
                readbacks['before'] = qtest(control, ['readl 0x50018000', 'readw 0x50018004', 'readl 0x50018018', 'readl 0x50100000'])
                if readbacks['before'] != [0x000c1b36, 0, 0, 0xffffffff]:
                    raise RuntimeError('fixture not reset/unassigned: ' + repr(readbacks))
                qmp_commands(qmp, [('cont', {})])
                deadline = time.monotonic() + 60
                while time.monotonic() < deadline:
                    text = SGR.sub(b'', serial.read_bytes()).decode(errors='replace') if serial.exists() else ''
                    panic = text.find('[panic]')
                    # Expected fail-stop evidence is a complete serial record.
                    if (panic >= 0 and '\n' in text[panic:]) or 'FAILED' in text:
                        if refusal == 'downstream' and 'programming uncertain; configuration and extents retained' in text and 'ring 3 ready' not in text:
                            readbacks['after'] = qtest(control, ['readw 0x50018004', 'readl 0x50018018',
                                                                'readw 0x50100004', 'readl 0x50100010',
                                                                'readw 0x50101004', 'readl 0x50101010'])
                            if readbacks['after'] != [0, 0x10100, 0, 0, 0, 0]:
                                raise RuntimeError('unexpected downstream publication: ' + repr(readbacks))
                            print('PASS', label, 'unknown downstream refused after bus publication; decoders/BME off and claims retained', flush=True)
                            return
                        if refusal != 'none' and 'reviewed boot allocation refused' in text and 'ring 3 ready' not in text:
                            readbacks['after'] = qtest(control, ['readw 0x50018004', 'readl 0x50018018', 'readl 0x50100000'])
                            if readbacks['after'] != [0, 0, 0xffffffff]:
                                raise RuntimeError('refusal changed configuration: ' + repr(readbacks))
                            print('PASS', label, 'unreviewed allocation refused without writes', flush=True)
                            return
                        raise RuntimeError('allocation guest failed: ' + text[-1200:])
                    if 'keytest: ready>' in text:
                        required = ['pci-allocate: segment=1 bridge buses=1..1 BAR=0x40000000 idle readback verified BME=off',
                                    'pci-allocate: final catalog epoch=1 resource claim retained; grants=0',
                                    '0001:01:00.0 device [1234:11e8]']
                        if refusal != 'none' or not all(marker in text for marker in required):
                            raise RuntimeError('missing allocation/catalog evidence')
                        readbacks['after'] = qtest(control, ['readl 0x50018018', 'readl 0x50018020', 'readw 0x50018004',
                                                            'readl 0x50100000', 'readl 0x50100010', 'readw 0x50100004', 'readl 0x40000000'])
                        if readbacks['after'] != [0x10100, 0x40004000, 2, 0x11e81234, 0x40000000, 2, 0x010000ed]:
                            raise RuntimeError('actual config/MMIO disagrees: ' + repr(readbacks))
                        print('PASS', label, 'kernel bus/window/BAR allocation and final catalog readback', flush=True)
                        return
                    if p.poll() is not None:
                        raise RuntimeError('QEMU exited')
                    time.sleep(.02)
                raise RuntimeError('allocation fixture timeout: ' + text[-1200:])
            finally:
                p.terminate()
                try: p.wait(timeout=5)
                except subprocess.TimeoutExpired: p.kill(); p.wait()
                (args.output / (label + '.readbacks.json')).write_text(json.dumps(readbacks, indent=2) + '\n')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--vendor', choices=['amd', 'intel'], default='amd')
    uefi.arguments(parser)
    args = parser.parse_args()
    for refusal in ['none', 'profile', 'unknown', 'downstream']:
        run(args, refusal)
