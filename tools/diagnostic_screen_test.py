#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Qualify diagnostic boot using actual framebuffer pixels, with no serial device."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import tempfile
import time
import zlib
import gpu_baseline
import uefi


def framebuffer_alphabet():
    font = Path(__file__).resolve().parent.parent / 'include/tunix/font8x8.h'
    glyphs = []
    for line in font.read_text().splitlines():
        values = re.findall(r'0x([0-9A-Fa-f]{2})', line.split('//')[0])
        if len(values) == 8:
            glyphs.append(tuple(int(value, 16) for value in values))
    return {glyphs[code]: chr(code) for code in range(32, 127)}


def decode_ppm(data, alphabet, *, full_screen=False):
    magic, dimensions, maximum, pixels = data.split(b'\n', 3)
    width, height = map(int, dimensions.split())
    if (magic != b'P6' or maximum != b'255' or width < 1 or height < 1 or
            len(pixels) != width * height * 3):
        raise ValueError(f'unexpected framebuffer format: {magic!r} {dimensions!r} {maximum!r}, {len(pixels)} bytes')
    if width < 640 or height < 400:
        return '', width, height, pixels  # Transient firmware/VGA modes precede GOP.
    lines = []
    for row in range(height // 16 if full_screen else 25):
        line = ''
        for column in range(width // 8 if full_screen else 80):
            glyph = []
            for y in range(8):
                bits = 0
                for x in range(8):
                    offset = ((row * 16 + 2 * y) * width + column * 8 + x) * 3
                    if any(pixels[offset:offset + 3]):
                        bits |= 1 << x
                glyph.append(bits)
            line += alphabet.get(tuple(glyph), '?')
        lines.append(line.rstrip())
    return '\n'.join(lines), width, height, pixels


def png(width, height, pixels):
    def chunk(kind, data):
        return (struct.pack('!I', len(data)) + kind + data +
                struct.pack('!I', zlib.crc32(kind + data)))
    scanlines = b''.join(b'\0' + pixels[y * width * 3:(y + 1) * width * 3]
                         for y in range(height))
    return (b'\x89PNG\r\n\x1a\n' +
            chunk(b'IHDR', struct.pack('!IIBBBBB', width, height, 8, 2, 0, 0, 0)) +
            chunk(b'IDAT', zlib.compress(scanlines)) + chunk(b'IEND', b''))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--qemu', required=True)
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--cpu', default='host,migratable=off')
    parser.add_argument('--cpu-pm', action='store_true')
    parser.add_argument('--timeout', type=float, default=120)
    parser.add_argument('--expect', default='diagnostic: preflight workload complete; remaining online')
    parser.add_argument('--forbid', action='append', default=[])
    parser.add_argument('--virtio-display', action='store_true')
    parser.add_argument('--inject-nmi', action='store_true',
                        help='after completion, require a stable fatal-exception screen')
    uefi.arguments(parser)
    args = parser.parse_args()
    if not args.uefi or not 5 <= args.timeout <= 300:
        parser.error('requires --uefi and a timeout between 5 and 300 seconds')
    args.output.mkdir(parents=True, exist_ok=True)
    # Each run retains its own evidence; a later success never erases a timeout.
    output = Path(tempfile.mkdtemp(prefix='run-', dir=args.output)).resolve()
    alphabet = framebuffer_alphabet()
    result = dict(passed=False, serial_device=False, frames=[],
                  image_sha256=hashlib.sha256(args.disk.read_bytes()).hexdigest())
    start = time.monotonic()
    try:
        with tempfile.TemporaryDirectory(prefix='tunix-diag-') as temporary:
            work = Path(temporary)
            path = work / 'qmp.sock'
            command = [args.qemu, '-machine', 'q35,hpet=off', '-accel', 'kvm',
                       '-cpu', args.cpu, '-smp', '2', '-m', '5G',
                       '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0',
                       '-boot', 'c', '-display', 'none', '-monitor', 'none',
                       *(gpu_baseline.DEVICE if args.virtio_display else []),
                       '-serial', 'none', '-nic', 'none', '-snapshot', '-no-reboot',
                       '-no-shutdown', '-qmp', f'unix:{path},server=on,wait=off',
                       *uefi.flags(args, work), '-overcommit',
                       'cpu-pm=on' if args.cpu_pm else 'cpu-pm=off']
            result['command'] = command
            with (output / 'qemu.log').open('wb') as log:
                process = subprocess.Popen(command, stdout=log, stderr=log,
                                           env=dict(os.environ, TMPDIR=str(work)))
                try:
                    deadline = start + args.timeout
                    while not path.exists():
                        if process.poll() is not None or time.monotonic() >= deadline:
                            raise RuntimeError('QEMU did not open QMP')
                        time.sleep(.02)
                    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as connection:
                        connection.settimeout(5)
                        connection.connect(str(path))
                        with connection.makefile('rwb', buffering=0) as stream:
                            def call(name, arguments=None):
                                stream.write(json.dumps(dict(execute=name, arguments=arguments or {})).encode() + b'\n')
                                while True:
                                    reply = json.loads(stream.readline())
                                    if 'error' in reply:
                                        raise RuntimeError(str(reply['error']))
                                    if 'return' in reply:
                                        return reply['return']
                            if 'QMP' not in json.loads(stream.readline()):
                                raise RuntimeError('missing QMP greeting')
                            call('qmp_capabilities')
                            if args.virtio_display:
                                result['displays'] = gpu_baseline.display_inventory(call('query-pci'))
                            previous, stable_since = None, None
                            expected, injected = args.expect, False
                            while time.monotonic() < deadline:
                                capture = work / 'screen.ppm'
                                call('screendump', dict(filename=str(capture)))
                                data = capture.read_bytes()
                                digest = hashlib.sha256(data).hexdigest()
                                screen, width, height, pixels = decode_ppm(data, alphabet)
                                elapsed = time.monotonic() - start
                                if digest != previous:
                                    name = f'frame-{len(result["frames"]):04d}'
                                    (output / (name + '.png')).write_bytes(png(width, height, pixels))
                                    (output / (name + '.txt')).write_text(screen + '\n')
                                    result['frames'].append(dict(name=name, seconds=elapsed, width=width, height=height, sha256=digest))
                                    previous, stable_since = digest, None
                                if any(marker in screen for marker in args.forbid):
                                    raise RuntimeError('forbidden text reached the screen')
                                if expected in screen:
                                    if stable_since is None:
                                        stable_since = time.monotonic()
                                    elif time.monotonic() - stable_since >= 2:
                                        if args.inject_nmi and not injected:
                                            call('inject-nmi')
                                            injected = True
                                            result['nmi_injected'] = True
                                            expected = 'exception: vector=0x0000000000000002'
                                            stable_since = None
                                            continue
                                        result['passed'] = True
                                        print(f'PASS: framebuffer-only boot and stable result screen; {output}')
                                        return
                                else:
                                    stable_since = None
                                time.sleep(.25)
                            result['registers'] = call('human-monitor-command', dict(**{'command-line': 'info registers'}))
                            raise RuntimeError('timed out waiting for the expected stable screen')
                finally:
                    if process.poll() is None:
                        process.terminate()
                        try:
                            process.wait(timeout=3)
                        except subprocess.TimeoutExpired:
                            process.kill()
                            process.wait()
    except (OSError, ValueError, RuntimeError) as error:
        result['error'] = str(error)
        raise SystemExit(f'FAIL: {error}; evidence: {output}') from error
    finally:
        result['seconds'] = time.monotonic() - start
        (output / 'result.json').write_text(json.dumps(result, indent=2) + '\n')


if __name__ == '__main__':
    main()
