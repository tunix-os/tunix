#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise the real AML interpreter with small injected SSDTs under BIOS/OVMF.

The byte emitters below build test inputs only; production parsing uses uACPI.
Fixtures define \\_SB.TST0 with _HID, _SEG, an executable _BBN and _CRS.
"""
from qemu_platform import GUEST_MEMORY_MIB
import argparse
from pathlib import Path
import struct
import subprocess
import tempfile
import time

from smoke import LOCAL_QEMU, SGR
import uefi


def package(opcode, body):
    # AML PkgLength includes its own encoding, but excludes the opcode.
    for width in range(1, 5):
        size = len(body) + width
        if size < (64 if width == 1 else 1 << (4 + 8 * (width - 1))):
            length = bytes([size]) if width == 1 else bytes([
                ((width - 1) << 6) | (size & 15),
                *[(size >> (4 + 8 * i)) & 255 for i in range(width - 1)]])
            return opcode + length + body
    raise ValueError('test AML too large')


def integer(value):
    return b'\x0c' + struct.pack('<I', value)


def name(key, value):
    return b'\x08' + key.encode('ascii') + value


def method(key, body):
    return package(b'\x14', key.encode('ascii') + b'\0' + body)


def buffer(data):
    return package(b'\x11', integer(len(data)) + data)


def fixture(case):
    bus_start = 0 if case == 'overlapping-root' else 32
    bus_end = 255 if case == 'overlapping-root' else 63
    bus = b'\x88\x0d\0' + struct.pack('<BBBHHHHH', 2, 12, 0, 0, bus_start, bus_end,
                                       0, bus_end - bus_start + 1)
    memory = b'\x8a\x2b\0' + struct.pack('<BBBQQQQQ', 0, 12, 1, 0,
                                          0x1000000000, 0x100000ffff,
                                          4096 if case == 'translated' else 0, 65536)
    resources = bus + memory + b'\x79\0'
    if case == 'truncated-resource':
        resources = bus + memory[:-1]
    hid = buffer(b'bad') if case == 'invalid-hid' else b'\x0dPNP0A08\0'
    body = name('_HID', hid) + name('_SEG', integer(0 if case == 'overlapping-root' else 7))
    # Method (_BBN, 0) { Sleep (1); Add (bus_start, Zero, Local0); Return (Local0); }
    body += method('_BBN', b'\x5b\x22\x01\x72' + integer(bus_start) + b'\0\x60\xa4\x60')
    if case == 'invalid-sta':
        body += name('_STA', b'\x0dbad\0')
    if case == 'absent-root':
        body += name('_STA', integer(0))
    prefix = b''
    if case in ('io-write', 'memory-read', 'load-write'):
        space = 0 if case == 'memory-read' else 1
        address = 0xfee00000 if space == 0 else 0x80
        # OperationRegion (REG0, SystemMemory/SystemIO, address, 1)
        body += b'\x5b\x80REG0' + bytes([space]) + integer(address) + integer(1)
        # Field (REG0, ByteAcc, NoLock, Preserve) { VAL0, 8 }
        body += package(b'\x5b\x81', b'REG0\x01VAL0\x08')
        prefix = b'\x70VAL0\x60' if case == 'memory-read' else b'\x70\x01VAL0'
        if case == 'load-write':
            body += prefix
            prefix = b''
    body += method('_CRS', prefix + b'\xa4' + buffer(resources))
    if case in ('osc-type', 'osc-control'):
        result = integer(1) if case == 'osc-type' else buffer(bytes([1, 0, 0, 0, 0, 0, 0, 0, 1, 0, 0, 0]))
        body += package(b'\x14', b'_OSC\x04\xa4' + result)
    body = package(b'\x10', b'\\_SB_' + package(b'\x5b\x82', b'TST0' + body))
    header = struct.pack('<4sIBB6s8sI4sI', b'SSDT', 36 + len(body), 2, 0,
                         b'TUNIX ', b'AMLTEST ', 1, b'TEST', 1)
    table = bytearray(header + body)
    table[9] = (-sum(table)) & 255
    return bytes(table)


def run(args, case):
    args.output.mkdir(parents=True, exist_ok=True)
    label = f'{"uefi" if args.uefi else "bios"}-{"runtime" if args.runtime else "aml"}-{case}'
    table = (args.output / f'{label}.aml').resolve()
    table.write_bytes(fixture(case))
    serial = (args.output / f'{label}.serial').resolve()
    positive = case in ('valid', 'absent-root')
    with tempfile.TemporaryDirectory(prefix='tunix-aml-') as work, (args.output / f'{label}.qemu.log').open('wb') as log:
        command = [str(LOCAL_QEMU), '-machine', 'q35', '-accel', 'kvm',
                   '-cpu', 'host,migratable=off', '-smp', '2', '-m', str(GUEST_MEMORY_MIB),
                   '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0',
                   '-boot', 'c', '-display', 'none', '-monitor', 'none', '-serial', f'file:{serial}',
                   '-nic', 'none', '-snapshot', '-no-reboot', '-no-shutdown',
                   '-acpitable', f'file={table}', *uefi.flags(args, work)]
        # QEMU opens the serial file asynchronously. Never accept a previous run.
        serial.unlink(missing_ok=True)
        process = subprocess.Popen(command, stdout=log, stderr=log)
        try:
            deadline = time.monotonic() + args.timeout
            while time.monotonic() < deadline:
                output = SGR.sub(b'', serial.read_bytes()).decode(errors='replace') if serial.exists() else ''
                if 'keytest: ready>' in output or '[panic] acpi: namespace discovery failed' in output:
                    break
                if process.poll() is not None:
                    raise RuntimeError(f'{label}: QEMU exited; see logs')
                time.sleep(.05)
            else:
                raise RuntimeError(f'{label}: timed out; see {serial}')
            marker = 'acpi: namespace roots copied; interpreter ' + ('retained' if args.runtime else 'released') + '; hardware ownership unchanged'
            if positive:
                if 'keytest: ready>' not in output or marker not in output or '[panic]' in output:
                    raise RuntimeError(f'{label}: missing successful discovery/userspace; see {serial}')
                if args.runtime:
                    for evidence in ('runtime retained profile=discovery', 'persistent concurrent evaluation passed',
                                     'work self-requeue/free and transitive drain passed'):
                        if evidence not in output:
                            raise RuntimeError(f'{label}: missing runtime evidence {evidence}')
                expected = 'acpi: root \\_SB_.TST0 segment=7 buses=32..63 windows=2'
                if case == 'valid' and 'pci: read-only inventory partial' not in output:
                    raise RuntimeError(f'{label}: missing partial-inventory status')
                if (expected in output) != (case == 'valid'):
                    raise RuntimeError(f'{label}: root presence mismatch; see {serial}')
                if case == 'valid' and 'begin=0x1000000000 end=0x1000010000' not in output:
                    raise RuntimeError(f'{label}: missing 64-bit window; see {serial}')
            else:
                if ('namespace discovery unavailable; PCI roots not published' not in output or
                        'keytest: ready>' not in output or '[panic]' in output or marker in output):
                    raise RuntimeError(f'{label}: invalid firmware was not rejected; see {serial}')
                if 'pci: read-only inventory unavailable functions=0' not in output:
                    raise RuntimeError(f'{label}: rejected namespace published PCI functions')
                if 'interpreter cleanup bytes=0 mappings=0' not in output:
                    raise RuntimeError(f'{label}: failure did not release interpreter state; see {serial}')
                if case in ('io-write', 'memory-read', 'load-write') and 'operation region access denied' not in output:
                    raise RuntimeError(f'{label}: missing explicit hardware-access rejection; see {serial}')
            print(f'PASS {label}: {"root snapshot and userspace" if positive else "rejection and cleanup"}')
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
    parser.add_argument('--runtime', action='store_true')
    uefi.arguments(parser)
    args = parser.parse_args()
    for case in ('valid', 'absent-root', 'truncated-resource', 'translated', 'overlapping-root',
                 'invalid-hid', 'invalid-sta', 'io-write', 'memory-read', 'load-write'):
        run(args, case)


if __name__ == '__main__':
    main()
