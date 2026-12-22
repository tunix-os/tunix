#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Boot real kernel service-image verification, including altered embedded images."""
from qemu_platform import GUEST_MEMORY_MIB, native_wait_args, native_wait_profile
import argparse
import hashlib
import json
import re
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import time

from smoke import LOCAL_QEMU, SGR
import uefi

ROOT = Path(__file__).resolve().parents[1]
VERIFIED = 'service-image: Ed25519/SHA-512 verified init and edu-drv; identity only'
POLICY = 'service-policy: compiled ceilings validated'
REJECTED = 'build authentication failed before userspace'
# Internal x86-64 C++ fixture layout, not a serialized policy ABI. Check the
# expected role/ABI prefix before altering it; source/ELF symbols remain required.
PROFILES = '_ZN6kernel14service_policy12_GLOBAL__N_1L8profilesE'


def symbol_offsets(kernel, elf):
    symbols = {}
    for line in subprocess.check_output(['nm', '-P', kernel], text=True).splitlines():
        fields = line.split()
        if (fields[0].startswith('tunix_service_') or
                fields[0] in ('tunix_init_start', 'tunix_device_policy_start', PROFILES)):
            symbols[fields[0]] = int(fields[2], 16)
    assert elf[:6] == b'\x7fELF\x02\x01'
    phoff = struct.unpack_from('<Q', elf, 32)[0]
    stride, count = struct.unpack_from('<HH', elf, 54)
    result = {}
    for name, address in symbols.items():
        for i in range(count):
            p = phoff + i * stride
            kind = struct.unpack_from('<I', elf, p)[0]
            offset, virtual = struct.unpack_from('<QQ', elf, p + 8)
            length = struct.unpack_from('<Q', elf, p + 32)[0]
            if kind == 1 and virtual <= address < virtual + length:
                result[name] = offset + address - virtual
                break
    return result


class FirmwareTimeout(RuntimeError):
    """OVMF did not hand off to a kernel that started console output."""


def boot(args, image, case, directory):
    serial = directory / f'{case}.serial'
    serial.unlink(missing_ok=True)
    with tempfile.TemporaryDirectory(prefix='vm.', dir=directory) as work:
        command = [str(LOCAL_QEMU), '-accel', 'kvm', '-machine', 'q35' if args.uefi else 'pc',
                   *native_wait_args('host,migratable=off', native_wait_profile()),
                   '-smp', '2', '-m', str(GUEST_MEMORY_MIB), '-display', 'none', '-monitor', 'none',
                   '-drive', f'file={image.resolve()},format=raw,if=ide',
                   '-serial', f'file:{serial.resolve()}', '-nic', 'none', '-snapshot',
                   '-no-reboot', '-no-shutdown', *uefi.flags(args, work)]
        (directory / f'{case}.command.json').write_text(json.dumps(command, indent=2) + '\n')
        with (directory / f'{case}.qemu.log').open('w') as log:
            process = subprocess.Popen(command, stdout=log, stderr=log)
            try:
                started = time.monotonic()
                deadline = started + 90
                while time.monotonic() < deadline:
                    text = SGR.sub(b'', serial.read_bytes()).decode(errors='replace') if serial.exists() else ''
                    if case == 'valid' and 'keytest: ready>' in text:
                        if (VERIFIED not in text or POLICY not in text or
                                'service-launch: init role active' not in text or
                                'init: signed device service ready' not in text or
                                'service-demo: passed' not in text or '[panic]' in text):
                            raise RuntimeError('missing authenticated production service execution')
                        return
                    if case != 'valid' and REJECTED in text:
                        expected = {'signature': r'service-image: rejected role=2 reason=6',
                                    'image': r'service-image: rejected role=1 reason=7',
                                    'device-policy': r'service-image: rejected role=13 reason=7',
                                    # All roles share the key, so the first checked role fails.
                                    'key': r'service-image: rejected role=[1-9][0-9]* reason=6',
                                    'policy': r'service-policy: rejected compiled profiles'}[case]
                        if (not re.search(expected + r'\r?\n', text) or POLICY in text or
                                'userspace: init PID=' in text or VERIFIED in text):
                            raise RuntimeError('incorrect rejection phase or userspace ran')
                        return
                    # Serial reads may stop between the panic prefix and its
                    # expected rejection message. Judge unexpected panics only
                    # after the complete line arrives, not an arbitrary chunk.
                    panic = any('[panic]' in line for line in text.split('\n')[:-1])
                    if panic or process.poll() is not None or (case != 'valid' and VERIFIED in text):
                        raise RuntimeError('unexpected guest result; see ' + str(serial))
                    if args.uefi and time.monotonic() - started > 20 and 'tunix:' not in text:
                        raise FirmwareTimeout('no kernel output after OVMF boot; see ' + str(serial))
                    time.sleep(.1)
                raise RuntimeError('guest timeout; see ' + str(serial))
            finally:
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--kernel', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--grub-dir', default='/usr/lib/grub/i386-pc')
    parser.add_argument('--grub-efi-dir', default='/usr/lib/grub/x86_64-efi')
    uefi.arguments(parser)
    args = parser.parse_args()
    directory = args.output / ('uefi' if args.uefi else 'bios')
    directory.mkdir(parents=True, exist_ok=True)
    original = args.kernel.read_bytes()
    assert b'-----BEGIN PRIVATE KEY-----' not in original
    offsets = symbol_offsets(args.kernel, original)
    role, abi = struct.unpack_from('<II', original, offsets[PROFILES])
    assert role and abi == 1
    changes = {'valid': None,
               'signature': offsets['tunix_service_edu_record_start'] + 223,
               'image': offsets['tunix_init_start'] + 4,
               'device-policy': offsets['tunix_device_policy_start'] + 4,
               'key': offsets['tunix_service_trust_start'],
               'policy': offsets[PROFILES] + 4}
    results = []
    for case, offset in changes.items():
        elf = bytearray(original)
        if offset is not None:
            elf[offset] ^= 1
        kernel, image = directory / f'{case}.elf', directory / f'{case}.img'
        kernel.write_bytes(elf)
        command = [sys.executable, str(ROOT / 'tools' / ('make_uefi.py' if args.uefi else 'make_disk.py')),
                   '--kernel', str(kernel), '--output', str(image), '--grub-dir',
                   args.grub_efi_dir if args.uefi else args.grub_dir]
        with (directory / f'{case}.build.log').open('w') as log:
            subprocess.run(command, stdout=log, stderr=log, check=True)
        for attempt in range(3):
            try:
                boot(args, image, case, directory)
            except FirmwareTimeout:
                if attempt == 2:
                    raise
                (directory / f'{case}.firmware-{attempt + 1}.serial').write_bytes(
                    (directory / f'{case}.serial').read_bytes())
            else:
                break
        results.append({'case': case, 'kernel_sha512': hashlib.sha512(elf).hexdigest(),
                        'patched_offset': offset, 'passed': True})
        (directory / 'results.json').write_text(json.dumps(results, indent=2) + '\n')
        print(f'PASS {directory.name}: service image {case}', flush=True)


if __name__ == '__main__':
    main()
