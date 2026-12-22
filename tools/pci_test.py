#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Compare tunix's read-only inventory with QMP, under BIOS or OVMF."""
from qemu_platform import GUEST_MEMORY_MIB
import argparse
import json
from pathlib import Path
import re
import subprocess
import tempfile
import time

from qemu_affinity import Qmp
from smoke import LOCAL_QEMU, SGR
import uefi


def qmp_inventory(buses):
    result = {}

    def visit(bus, devices):
        for device in devices:
            address = (0, bus, device['slot'], device['function'])
            identity = (device['id']['vendor'], device['id']['device'])
            if address in result:
                raise RuntimeError(f'duplicate QMP address {address}')
            result[address] = identity
            bridge = device.get('pci_bridge')
            if bridge and 'devices' in bridge:
                visit(bridge['bus']['secondary'], bridge['devices'])

    for bus in buses:
        visit(bus['bus'], bus['devices'])
    return result


def run(args, iommu):
    label = f'{args.machine}-{"uefi" if args.uefi else "bios"}-{iommu}-{args.transport}'
    args.output.mkdir(parents=True, exist_ok=True)
    serial = (args.output / f'{label}.serial').resolve()
    log_path = args.output / f'{label}.qemu.log'
    with tempfile.TemporaryDirectory(prefix='tunix-pci-') as work, log_path.open('w+b') as log:
        work = Path(work)
        command = [str(LOCAL_QEMU), '-machine', f'{args.machine},kernel-irqchip=split',
                   '-accel', 'kvm', '-cpu', 'host,migratable=off', '-smp', '2', '-m', str(GUEST_MEMORY_MIB),
                   '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0',
                   '-boot', 'c', '-display', 'none', '-monitor', 'none', '-serial', f'file:{serial}',
                   '-nic', 'none', '-snapshot', '-no-reboot', '-no-shutdown',
                   '-qmp', f'unix:{work}/qmp.sock,server=on,wait=off',
                   *uefi.flags(args, work)]
        if args.machine == 'q35':
            command += ['-device', 'pcie-root-port,id=rp1,bus=pcie.0,addr=2.0,multifunction=on',
                        '-device', 'pcie-root-port,id=rp2,bus=pcie.0,addr=2.1,chassis=2',
                        '-device', 'pcie-pci-bridge,id=bridge,bus=rp1',
                        '-device', 'e1000,bus=bridge,addr=3',
                        '-device', 'e1000e,bus=rp2,addr=0']
        else:
            command += ['-device', 'pci-bridge,id=br1,bus=pci.0,addr=3.0,chassis_nr=1,multifunction=on',
                        '-device', 'pci-bridge,id=br2,bus=pci.0,addr=3.1,chassis_nr=2',
                        '-device', 'e1000,bus=br1,addr=3',
                        '-device', 'e1000,bus=br2,addr=0']
        if args.resources:
            command += ['-device', 'pcie-root-port,id=rp3,bus=pcie.0,addr=3,chassis=3',
                        '-device', 'pcie-pci-bridge,id=testbridge,bus=rp3',
                        '-device', 'edu,bus=testbridge,addr=1',
                        '-device', 'pci-testdev,bus=testbridge,addr=2,membar=8G']
        if iommu != 'none':
            command += ['-device', 'intel-iommu,intremap=on' if iommu == 'intel' else 'amd-iommu']
        # These are sequential functional checks, not timing comparisons.
        # QEMU opens the serial file asynchronously. Never accept a previous run.
        serial.unlink(missing_ok=True)
        process = subprocess.Popen(command, stdout=log, stderr=log)
        qmp = None
        try:
            qmp = Qmp(work / 'qmp.sock', process)
            deadline = time.monotonic() + args.timeout
            while time.monotonic() < deadline:
                output = SGR.sub(b'', serial.read_bytes()).decode(errors='replace') if serial.exists() else ''
                if 'keytest: ready>' in output:
                    break
                if process.poll() is not None or '[panic]' in output:
                    raise RuntimeError(f'{label}: QEMU exited or kernel panicked; see {serial}')
                time.sleep(.1)
            else:
                raise RuntimeError(f'{label}: boot timed out; see {serial}')
            raw = qmp.command('query-pci')
            (args.output / f'{label}.qmp.json').write_text(json.dumps(raw, indent=2) + '\n')
            rows = re.findall(r'pci: ([0-9a-f]{4}):([0-9a-f]{2}):([0-9a-f]{2})\.([0-7]) '
                              r'[^\n]*?\[([0-9a-f]{4}):([0-9a-f]{4})\]', output)
            guest = {}
            for row in rows:
                values = tuple(int(v, 16) for v in row)
                if values[:4] in guest:
                    raise RuntimeError(f'{label}: duplicate guest address')
                guest[values[:4]] = values[4:]
            expected = qmp_inventory(raw)
            if guest != expected:
                raise RuntimeError(f'{label}: inventory mismatch\nguest={guest}\nQMP={expected}')
            if not any(a[1] for a in guest) or not any(a[3] for a in guest):
                raise RuntimeError(f'{label}: missing nonzero bus/multifunction coverage')
            match = re.search(r'pci: firmware MCFG=(\d+) DMAR=(\d+) IVRS=(\d+)', output)
            if not match:
                raise RuntimeError(f'{label}: missing firmware summary')
            mcfg, dmar, ivrs = map(int, match.groups())
            if mcfg != (1 if args.machine == 'q35' else 0) or bool(dmar) != (iommu == 'intel') or bool(ivrs) != (iommu == 'amd'):
                raise RuntimeError(f'{label}: unexpected firmware tables {match.groups()}')
            if f'pci: catalog epoch=1 functions={len(guest)} isolation-groups=' not in output:
                raise RuntimeError(f'{label}: missing immutable device catalog')
            marker = f'pci: read-only inventory complete functions={len(guest)} transport={args.transport}'
            if marker not in output:
                raise RuntimeError(f'{label}: missing completion marker')
            if output.index(marker) >= output.index('userspace: init PID=1 ring 3 ready'):
                raise RuntimeError(f'{label}: summary was emitted after userspace')
            for summary in ('acpi: RSDP revision=', 'platform: CPUs enabled=2 online=2',
                            'clock: selected=', 'iommu: DMAR='):
                if summary not in output:
                    raise RuntimeError(f'{label}: missing platform summary {summary}')
            if not args.resources and 'DMA=not enabled by tunix interrupt-remapping=not enabled by tunix' not in output:
                raise RuntimeError(f'{label}: inventory implied active isolation')
            if args.resources:
                if 'pci: provider acquired epoch=' not in output:
                    raise RuntimeError(f'{label}: missing generic acquisition evidence')
                actual = {}
                for row in re.findall(r'pci: BAR (0x[0-9a-f]+):(0x[0-9a-f]+):(0x[0-9a-f]+)\.(0x[0-9a-f]+) '
                                      r'index=(\d+) begin=(0x[0-9a-f]+) end=(0x[0-9a-f]+) io=(\d+) wide=(\d+)', output):
                    address = tuple(int(v, 16) for v in row[:4])
                    key = (*address, int(row[4]))
                    if key in actual:
                        raise RuntimeError(f'{label}: duplicate BAR output')
                    actual[key] = (int(row[5], 16), int(row[6], 16) - int(row[5], 16), int(row[7]), int(row[8]))
                expected_bars = {}
                def collect(bus, devices):
                    for device in devices:
                        if (device['id']['vendor'], device['id']['device']) in ((0x1234, 0x11e8), (0x1b36, 5)):
                            for region in device['regions']:
                                key = (0, bus, device['slot'], device['function'], region['bar'])
                                expected_bars[key] = (region['address'], region['size'], int(region['type'] == 'io'), int(region.get('mem_type_64', False)))
                        bridge = device.get('pci_bridge')
                        if bridge and 'devices' in bridge:
                            collect(bridge['bus']['secondary'], bridge['devices'])
                for bus in raw:
                    collect(bus['bus'], bus['devices'])
                if actual != expected_bars or len(actual) != 4:
                    raise RuntimeError(f'{label}: BAR mismatch guest={actual} QMP={expected_bars}')
                if not any(v[3] and v[0] >= 1 << 32 and v[1] == 8 << 30 for v in actual.values()):
                    raise RuntimeError(f'{label}: missing actual 64-bit BAR extent above 4 GiB')
                if 'pci: resource conflicts RAM/ECAM/display/BAR rejected' not in output:
                    raise RuntimeError(f'{label}: missing conflict rejection evidence')
                if not re.search(r'pci: fixture resources claimed=\d+ devices=2 BAR save/restore verified BME=off', output):
                    raise RuntimeError(f'{label}: missing resource/restore evidence')
            if not re.search(r'pci: firmware resource tree ready nodes=[1-9][0-9]*', output):
                raise RuntimeError(f'{label}: missing firmware resource tree evidence')
            if args.namespace:
                if ('acpi: root \\_SB_.PCI0 segment=0 buses=0..255' not in output or
                    'acpi: namespace roots copied; interpreter released; hardware ownership unchanged' not in output or
                    'interpreter cleanup bytes=0 mappings=0' not in output):
                    raise RuntimeError(f'{label}: missing AML root/cleanup evidence')
            print(f'PASS {label}: {len(guest)} functions match QMP; firmware records {match.groups()}')
        finally:
            if qmp is not None:
                qmp.close()
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=5)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--timeout', type=float, default=90)
    parser.add_argument('--iommu', choices=('all', 'none', 'intel', 'amd'), default='all')
    parser.add_argument('--resources', action='store_true', help='add owned test devices and compare BAR extents')
    parser.add_argument('--namespace', action='store_true', help='require AML root/cleanup evidence')
    parser.add_argument('--machine', choices=('q35', 'pc'), default='q35')
    parser.add_argument('--transport', choices=('ECAM', 'CF8'), default='ECAM')
    uefi.arguments(parser)
    args = parser.parse_args()
    if args.machine == 'pc' and (args.iommu != 'none' or args.resources or args.transport != 'CF8'):
        parser.error('pc profile requires --iommu none --transport CF8 and no resource harness')
    for iommu in ('none', 'intel', 'amd') if args.iommu == 'all' else (args.iommu,):
        run(args, iommu)


if __name__ == '__main__':
    main()
