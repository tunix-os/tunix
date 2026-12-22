#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Golden AML fixtures for the generic ACPI hardware adapters."""
from qemu_platform import GUEST_MEMORY_MIB
import argparse
import json
from pathlib import Path
import struct
import subprocess
import tempfile
import time

from acpi_namespace_test import package, integer, name, method, fixture, buffer
from smoke import LOCAL_QEMU, SGR
import uefi
from iommu_test import qmp_commands


def region(key, space, base, size):
    return b'\x5b\x80' + key.encode() + bytes([space]) + base + integer(size)


def field(key, flags, fields):
    return package(b'\x5b\x81', key.encode() + bytes([flags]) + fields)


def hardware_fixture():
    body = name('_ADR', integer(4 << 16))
    body += name('INIT', integer(0))
    body += region('KBDD', 1, integer(0x64), 1)
    body += field('KBDD', 1, b'PD64\x08')
    # Match the two i8042 status reads in Gigabyte F34's _PIC -> DSPI.
    body += method('_INI', b'\x70PD64\x60' * 2 + b'\x70' + integer(0x1234) + b'INIT')
    body += method('RINI', b'\xa4INIT')
    body += method('NTFY', b'\x86\\/\x03_SB_PCI0TDEV' + integer(0x80) + b'\xa4\x01')
    body += region('PCFG', 2, integer(0), 256)
    # DWord field: identity, skip to BAR0, BAR0 and BAR1. ReservedField
    # bit lengths use AML PkgLength encoding without including encoding bytes.
    body += field('PCFG', 3, b'IDEN\x20\x00\x40\x06BAR0\x20BAR1\x20')
    body += method('RDID', b'\xa4IDEN')
    for prefix, space, bar, mask, size, entry in (
            # Exercise sparse firmware declarations against real emulated registers.
            ('M', 0, b'BAR0', 0xfffffff0, 8 << 20, 'MTST'),
            ('I', 1, b'BAR1', 0xfffffffc, 256, 'ITST')):
        reg, sel, off, data, count, target, value = [
            (prefix + part).encode() for part in ('REG', 'SEL', 'OFF', 'DAT', 'CNT', 'TGT', 'VAL')]
        code = region(reg.decode(), space, b'\x7b' + bar + integer(mask) + b'\x60', size)
        code += field(reg.decode(), 3, sel + b'\x20' + off + b'\x20' + data + b'\x20' + count + b'\x20')
        # Select no-eventfd test; derive its data register from the device header.
        code += b'\x70\x00' + sel
        code += region(target.decode(), space, b'\x72\x60' + off + b'\x61', 1)
        code += field(target.decode(), 1, value + b'\x08')
        code += b'\x70' + data + value + b'\xa4' + count
        body += package(b'\x14', entry.encode() + b'\x08' + code)  # Serialized method.
    body = package(b'\x10', b'\\._SB_PCI0' + package(b'\x5b\x82', b'TDEV' + body))
    reserved = name('_HID', b'\x0dTUNX0001\0') + name('_CID', b'\x0dPNP0C02\0')
    reserved += name('_CRS', buffer(b'\x4b\x20\x05\x08\x79\0'))
    body += package(b'\x10', b'\\_SB_' + package(b'\x5b\x82', b'RSRV' + reserved))
    header = struct.pack('<4sIBB6s8sI4sI', b'SSDT', 36 + len(body), 2, 0,
                         b'TUNIX ', b'REGTEST ', 1, b'TEST', 1)
    table = bytearray(header + body)
    table[9] = (-sum(table)) & 255
    return bytes(table)


def run(args, machine, case):
    label = f'{"uefi" if args.uefi else "bios"}-{machine}-{case}'
    serial = (args.output / (label + '.serial')).resolve()
    table = (args.output / (label + '.aml')).resolve()
    if case == 'regions':
        data = hardware_fixture()
    elif case == 'denied-keyboard-command':
        data = bytearray(fixture('io-write'))
        data = data.replace(b'\x5b\x80REG0\x01' + integer(0x80),
                            b'\x5b\x80REG0\x01' + integer(0x64))
        data[9] = 0
        data[9] = (-sum(data)) & 255
    elif case.startswith('osc-'):
        data = fixture(case)
    else:
        data = bytearray(fixture('memory-read'))
        old = b'\x5b\x80REG0\x00' + integer(0xfee00000)
        space, address = (1, 0x60) if case == 'denied-keyboard' else (0, 0x100000 if case == 'denied-ram' else 0xfee00000)
        data = data.replace(old, b'\x5b\x80REG0' + bytes([space]) + integer(address))
        data[9] = 0
        data[9] = (-sum(data)) & 255
    table.write_bytes(data)
    serial.unlink(missing_ok=True)
    with tempfile.TemporaryDirectory(prefix='tunix-acpi-hw-') as work, (args.output / (label + '.qemu.log')).open('wb') as log:
        qmp = Path(work) / 'qmp.sock'
        platform = machine + ',kernel-irqchip=' + args.irqchip
        command = [str(LOCAL_QEMU), '-machine', platform, '-accel', 'kvm',
                   '-cpu', 'host,migratable=off', '-smp', '2', '-m', str(GUEST_MEMORY_MIB),
                   '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0',
                   '-boot', 'c', '-display', 'none', '-monitor', 'none', '-serial', f'file:{serial}',
                   '-qmp', f'unix:{qmp},server=on,wait=off',
                   '-nic', 'none', '-snapshot', '-no-reboot', '-no-shutdown',
                   '-device', 'pci-testdev,addr=4', '-acpitable', f'file={table}',
                   *uefi.flags(args, work)]
        (args.output / (label + '.command.json')).write_text(json.dumps(command, indent=2) + '\n')
        process = subprocess.Popen(command, stdin=subprocess.DEVNULL, stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + args.timeout
            while time.monotonic() < deadline:
                output = SGR.sub(b'', serial.read_bytes()).decode(errors='replace') if serial.exists() else ''
                panic = output.find('[panic]')
                # Serial records arrive incrementally. A panic prefix alone is
                # not the complete expected refusal message.
                if (panic >= 0 and '\n' in output[panic:]) or 'keytest: ready>' in output:
                    break
                if process.poll() is not None:
                    raise RuntimeError(f'{label}: emulator exited; see {log.name}')
                time.sleep(.05)
            else:
                raise RuntimeError(f'{label}: timeout; see {serial}')
            if case == 'regions':
                for marker in ('AML PCIConfig/MMIO/PIO live access passed',
                               'live firmware mapping/cache/retirement passed',
                               'persistent concurrent evaluation passed',
                               'ACPI mode and namespace initialization complete',
                               'firmware _CID/_CRS reservation conflict passed',
                               'Notify dispatch/drain/handler retirement passed',
                               'runtime GPE handlers enabled',
                               'runtime retained profile=hardware', 'keytest: ready>'):
                    if marker not in output:
                        raise RuntimeError(f'{label}: missing {marker}; see {serial}')
                if '[panic]' in output:
                    raise RuntimeError(f'{label}: unexpected panic; see {serial}')
                if args.storm:
                    for _ in range(8):
                        qmp_commands(qmp, [('system_powerdown', {})])
                        time.sleep(.03)
                    end = time.monotonic() + 5
                    while time.monotonic() < end:
                        output = SGR.sub(b'', serial.read_bytes()).decode(errors='replace')
                        if ('SCI storm contained; delivery masked and firmware state retained' in output and
                                'vector=0x0000000000000002' in output):
                            print(f'PASS {label}: bounded SCI storm masked; peer fatal NMI', flush=True)
                            return
                        time.sleep(.02)
                    raise RuntimeError(f'{label}: missing storm containment evidence; see {serial}')
                if machine == 'pc':
                    before = output.count('GPE worker callback completed')
                    qmp_commands(qmp, [('device_add', {'driver': 'pci-testdev', 'id': 'event-device', 'addr': '5'})])
                    end = time.monotonic() + 5
                    while time.monotonic() < end:
                        output = SGR.sub(b'', serial.read_bytes()).decode(errors='replace')
                        if (output.count('GPE worker callback completed') > before and
                                'Notify \\_SB_.PCI0.S28_ value=0x1; no device ownership change' in output):
                            break
                        time.sleep(.02)
                    else:
                        raise RuntimeError(f'{label}: real hotplug GPE/Notify missing; see {serial}')
                for count in range(1, 4):
                    qmp_commands(qmp, [('system_powerdown', {})])
                    end = time.monotonic() + 5
                    while time.monotonic() < end:
                        output = SGR.sub(b'', serial.read_bytes()).decode(errors='replace')
                        if output.count('fixed power-button event') >= count:
                            break
                        time.sleep(.02)
                    else:
                        raise RuntimeError(f'{label}: fixed SCI event {count} missing; see {serial}')
                    if '[panic]' in output:
                        raise RuntimeError(f'{label}: panic during SCI; see {serial}')
            else:
                space = 'SystemIO' if case.startswith('denied-keyboard') else 'SystemMemory'
                operation = 'perform IO' if case.startswith('denied-keyboard') else 'attach'
                denial = f'unable to {operation} ({space}) operation region \\_SB_.TST0.REG0'
                if case.startswith('osc-'):
                    denial = '_OSC=rejected native-control=0'
                if (denial not in output or
                        '[panic] acpi: initialization failed; firmware state retained' not in output):
                    raise RuntimeError(f'{label}: missing region rejection/fail-stop evidence; see {serial}')
            print(f'PASS {label}', flush=True)
        except Exception:
            # Preserve firmware/early-entry context as well as serial output.
            # A timeout before the kernel banner otherwise leaves no diagnosis.
            if process.poll() is None:
                try:
                    state = qmp_commands(qmp, [('screendump', {'filename': str((args.output / (label + '.failure.png')).resolve()), 'format': 'png'}), ('query-status', {}),
                        ('human-monitor-command', {'command-line': 'info registers'}),
                        ('human-monitor-command', {'command-line': 'x /12i $pc'})])
                    (args.output / (label + '.failure.json')).write_text(json.dumps(state, indent=2) + '\n')
                except Exception as error:
                    (args.output / (label + '.failure.json')).write_text(json.dumps({'capture_error': str(error)}) + '\n')
            raise
        finally:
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
    parser.add_argument('--timeout', type=float, default=45)
    parser.add_argument('--irqchip', choices=('on', 'split'), default='on',
                        help='select KVM interrupt-controller emulation for firmware comparisons')
    parser.add_argument('--storm', action='store_true')
    uefi.arguments(parser)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    for machine in ('q35', 'pc'):
        cases = ('regions',) if args.storm else ('regions', 'denied-controller', 'denied-keyboard', 'denied-keyboard-command', 'denied-ram', 'osc-type', 'osc-control')
        for case in cases:
            run(args, machine, case)


if __name__ == '__main__':
    main()
