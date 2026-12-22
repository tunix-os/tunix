#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise actual PS/2 IRQ input, devfs and userspace terminal reads in QEMU."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import re
import socket
import subprocess
import tempfile
import time
import gpu_baseline
import uefi
from qemu_platform import GUEST_MEMORY_MIB, iommu_flags


LOCAL_QEMU = Path(__file__).resolve().parent.parent / "build/tools/qemu-build/qemu-system-x86_64"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--virtio-display', action='store_true')
    parser.add_argument('--utf8-display', action='store_true', help='verify Unicode console glyphs')
    parser.add_argument('--less', action='store_true', help='exercise native pager lifecycle')
    parser.add_argument('--top', action='store_true', help='exercise interactive top lifecycle')
    parser.add_argument('--usb', action='store_true', help='use xHCI keyboard with PS/2 disabled')
    parser.add_argument('--output', type=Path)
    parser.add_argument('--qemu', default=str(LOCAL_QEMU))
    parser.add_argument('--disk', type=Path, required=True)
    parser.add_argument('--accel', choices=('kvm', 'tcg'), default='kvm')
    parser.add_argument('--cpu', default='host,migratable=off')
    parser.add_argument('--cpus', type=int, default=4)
    parser.add_argument('--machine', default='pc')
    parser.add_argument('--timeout', type=float, default=60)
    parser.add_argument('--memory', default=str(GUEST_MEMORY_MIB))
    parser.add_argument('--cpu-pm', action='store_true')
    parser.add_argument('--require-vfs-tests', action='store_true')
    parser.add_argument('--require-busybox-tests', action='store_true')
    parser.add_argument('--busybox', action='store_true', help='exercise the default BusyBox sh')
    parser.add_argument('--bash', action='store_true', help='exercise the native interactive Bash profile')
    parser.add_argument('--iommu', choices=('none', 'amd', 'intel'), default='none')
    uefi.arguments(parser)
    args = parser.parse_args()
    if args.virtio_display and not (args.uefi and args.output and args.machine == 'q35'):
        parser.error('--virtio-display requires --uefi, --output and --machine q35')
    if args.usb and (args.iommu == 'none' or 'i8042=off' not in args.machine.split(',')):
        parser.error('--usb requires IOMMU and i8042=off')
    if args.iommu != 'none' and (args.machine.split(',')[0] != 'q35' or
                                 'kernel-irqchip=split' not in args.machine.split(',')):
        parser.error('--iommu requires a Q35 machine with split IRQ chip')
    if args.cpu_pm and args.accel != 'kvm':
        parser.error('--cpu-pm requires --accel kvm')
    if args.cpus < 1 or args.timeout <= 0:
        parser.error('cpus and timeout must be positive')
    with tempfile.TemporaryDirectory(prefix='tunix-keyboard-') as temporary:
        work = Path(temporary)
        serial, qmp = work / 'serial.log', work / 'qmp.sock'
        with (work / 'qemu.log').open('w+b') as log:
            environment = os.environ.copy()
            environment['TMPDIR'] = str(work)
            process = subprocess.Popen([
                args.qemu, '-machine', args.machine, '-accel', args.accel,
                '-m', args.memory, '-smp', str(args.cpus), '-cpu', args.cpu,
                '-drive', f'file={args.disk.resolve()},format=raw,if=ide,index=0',
                '-boot', 'c', '-display', 'none', '-monitor', 'none',
                '-qmp', f'unix:{qmp},server=on,wait=off', '-serial', f'file:{serial}',
                '-nic', 'none', '-snapshot', '-no-reboot', '-no-shutdown',
                *(gpu_baseline.DEVICE if args.virtio_display else []),
                *uefi.flags(args, work), *iommu_flags(args.iommu),
                *(['-device','qemu-xhci,id=usb,msi=on,msix=off','-device','usb-kbd,bus=usb.0'] if args.usb else []),
                '-overcommit', 'cpu-pm=on' if args.cpu_pm else 'cpu-pm=off'
            ], stdout=log, stderr=log, env=environment)
            passed = False
            connection = None
            stream = None
            deadline = time.monotonic() + args.timeout

            def transcript():
                content = serial.read_bytes() if serial.exists() else b''
                return re.sub(rb'\x1b\[[0-9;]*m', b'', content).decode(errors='replace')

            def wait(marker):
                while time.monotonic() < deadline:
                    text = transcript()
                    if 'FAILED' in text or '[panic]' in text:
                        raise RuntimeError('guest assertion/panic')
                    if marker in text:
                        return
                    if process.poll() is not None:
                        break
                    time.sleep(0.02)
                raise RuntimeError(f'timed out waiting for {marker!r}')

            def command(name, arguments=None):
                packet = {'execute': name}
                if arguments is not None:
                    packet['arguments'] = arguments
                stream.write(json.dumps(packet).encode() + b'\n')
                stream.flush()
                while True:
                    line = stream.readline()
                    if not line:
                        raise RuntimeError('QMP disconnected')
                    response = json.loads(line)
                    if 'error' in response:
                        raise RuntimeError(f'QMP: {response["error"]}')
                    if 'return' in response:
                        return response['return']

            def display_contains(expected, bottom_right=False, retry_until=None):
                if not args.uefi:
                    capture = work / 'vga.bin'
                    command('human-monitor-command', {
                        'command-line': f'pmemsave 0xb8000 4000 "{capture}"'})
                    if not capture.exists() or expected.encode() not in capture.read_bytes()[::2]:
                        raise RuntimeError('expected text missing from VGA')
                    return
                # Decode actual rendered pixels, independently of serial and
                # the kernel's RAM cell buffer. QEMU exposes the display as PPM.
                if retry_until is None:
                    retry_until = time.monotonic() + 3
                capture = work / 'display.ppm'
                command('screendump', {'filename': str(capture)})
                magic, dimensions, maximum, pixels = capture.read_bytes().split(b'\n', 3)
                width, height = map(int, dimensions.split())
                if magic != b'P6' or maximum != b'255' or width < 640 or height < 400:
                    raise RuntimeError('unexpected framebuffer screenshot')
                font = Path(__file__).resolve().parent.parent / 'include/tunix/font8x8.h'
                glyphs = []
                for line in font.read_text().splitlines():
                    values = re.findall(r'0x([0-9A-Fa-f]{2})', line.split('//')[0])
                    if len(values) == 8:
                        glyphs.append(tuple(int(value, 16) for value in values))
                alphabet = {glyphs[code]: chr(code) for code in range(32, 127)}
                print(f'QEMU RGB display {width}x{height}, {width // 8}x{height // 16} cells', flush=True)
                screen = ''
                for row in range(height // 16):
                    for column in range(width // 8):
                        bits = []
                        for y in range(8):
                            pattern = 0
                            for x in range(8):
                                offset = ((row * 16 + y * 2) * width + column * 8 + x) * 3
                                if any(pixels[offset:offset + 3]):
                                    pattern |= 1 << x
                            bits.append(pattern)
                        screen += alphabet.get(tuple(bits), '?')
                    screen += '\n'
                if (bottom_right and not screen.rstrip('\n').endswith(expected)) or expected not in screen:
                    # Serial output is published before the VT finishes painting dirty rows.
                    if time.monotonic() < retry_until:
                        time.sleep(.05)
                        return display_contains(expected, bottom_right, retry_until)
                    raise RuntimeError(f'expected text missing from RGB display: {screen!r}')

                if args.virtio_display:
                    if (width, height) != (1920, 1080):
                        raise RuntimeError(f'unexpected interactive GOP mode {width}x{height}')
                    geometry = re.search(r'boot: firmware=UEFI framebuffer=(0x[0-9a-fA-F]+) '
                                         r'bytes=(\d+) size=(\d+)x(\d+) pitch=(\d+) bpp=(\d+)',
                                         transcript())
                    if not geometry:
                        raise RuntimeError('guest did not report its UEFI framebuffer')
                    address, size, w, h, pitch, bpp = (int(n, 0) for n in geometry.groups())
                    if (w, h, bpp) != (width, height, 32) or pitch < w * 4 or size < pitch * h:
                        raise RuntimeError(f'inconsistent guest framebuffer: {geometry.group()}')
                    report = dict(address=hex(address), width=w, height=h, pitch=pitch, bpp=bpp,
                                  bytes=size, columns=w // 8, rows=h // 16)
                    (args.output / 'gop.json').write_text(json.dumps(report, indent=2) + '\n')
                    from diagnostic_screen_test import png
                    (args.output / 'shell.png').write_bytes(png(width, height, pixels))

            def wait_new(marker, previous):
                while time.monotonic() < deadline:
                    if transcript().count(marker) > previous:
                        return
                    time.sleep(0.02)
                raise RuntimeError('missing new marker: ' + marker)

            def key(name):
                # QEMU generates make/break bytes through the emulated keyboard,
                # not a kernel injection hook or a serial-input substitution.
                command('human-monitor-command', {'command-line': f'sendkey {name} 10'})
                time.sleep(0.025)

            def keys(names):
                for name in names:
                    key(name)

            try:
                while not qmp.exists() and time.monotonic() < deadline:
                    if process.poll() is not None:
                        raise RuntimeError('QEMU exited before QMP startup')
                    time.sleep(0.02)
                connection = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                connection.settimeout(3)
                connection.connect(str(qmp))
                stream = connection.makefile('rwb')
                greeting = json.loads(stream.readline())
                if 'QMP' not in greeting:
                    raise RuntimeError('invalid QMP greeting')
                command('qmp_capabilities')
                if args.virtio_display:
                    args.output.mkdir(parents=True, exist_ok=True)
                    inventory = gpu_baseline.display_inventory(command('query-pci'))
                    (args.output / 'pci-displays.json').write_text(json.dumps(inventory, indent=2) + '\n')
                if args.bash or args.busybox:
                    wait('tunix$ ')
                    if args.require_busybox_tests:
                        wait('userspace: native BusyBox installed aliases/commands/authority passed')
                    # Compare complete output lines so terminal echo cannot pass
                    # a test without the shell actually executing the command.
                    shell_name = 'busybox' if args.busybox else 'bash'
                    keys(['e', 'c', 'h', 'o', 'spc', 'n', 'a', 't', 'i', 'v', 'x',
                          'backspace', 'e', 'minus'] + list(shell_name) + ['ret'])
                    wait('\nnative-' + shell_name + '\r\n')
                    keys(['p', 'w', 'd', 'ret'])
                    wait('\n/\r\n')
                    display_contains('native-' + shell_name)
                    if args.utf8_display:
                        from terminal_fixture import Keyboard, verify_display
                        keyboard = Keyboard(qmp, command=command)
                        keyboard.type_text('echo "$LANG"\n')
                        wait('\nC.UTF-8\r\n')
                        keyboard.type_text(r"printf '\033[2J\033[3;4H\033[36m\303\251"
                                           r"\342\224\234\342\224\200\342\224\200\033[0m\n'"
                                           + '\n')
                        wait("é├──")
                        verify_display(qmp, serial, 'é├──', uefi=args.uefi, command=command)
                        print('UTF-8 console glyphs verified', flush=True)
                    if args.bash:
                        # A child interactive shell times out without exiting
                        # PID 1. The parent must regain its ordinary prompt.
                        prompts = transcript().count('tunix$ ')
                        text = 'TMOUT=1 /bin/bash --noprofile --norc -i\n'
                        symbols = {'=': 'equal', ' ': 'spc', '/': 'slash',
                                   '-': 'minus', '\n': 'ret'}
                        keys([symbols.get(c, 'shift-' + c.lower() if c.isupper() else c)
                              for c in text])
                        wait('auto-logout')
                        wait_new('tunix$ ', prompts + 1)
                    if args.busybox:
                        # Exercise the real management tools against init's
                        # zero-NIC provider, through the ordinary terminal path.
                        keys(list('ip') + ['spc'] + list('link') + ['ret'])
                        wait('lo: UP mtu')
                        keys(list('ip') + ['spc'] + list('link') + ['spc'] + list('set') +
                             ['spc'] + list('lo') + ['spc'] + list('down') + ['ret'])
                        keys(list('ip') + ['spc'] + list('link') + ['ret'])
                        wait('lo: DOWN mtu')
                        keys(list('ip') + ['spc'] + list('link') + ['spc'] + list('set') +
                             ['spc'] + list('lo') + ['spc'] + list('up') + ['ret'])
                        keys(list('ip') + ['spc'] + list('addr') + ['ret'])
                        wait('127.0.0.1/8 dev lo')
                    if args.less:
                        keys(list('ls') + ['spc', 'slash'] + list('bin') +
                             ['spc', 'shift-backslash', 'spc'] + list('less') + ['ret'])
                        wait('busybox')
                        time.sleep(0.3)
                        display_contains('busybox')
                        # Move down a page, return, then search using noncanonical
                        # input through the ordinary service-owned line discipline.
                        key('spc')
                        key('b')
                        keys(['slash'] + list('less') + ['ret'])
                        time.sleep(0.2)
                        stopped = transcript().count('TSTP')
                        prompts = transcript().count('tunix$ ')
                        key('ctrl-z')
                        wait_new('TSTP', stopped)
                        wait_new('tunix$ ', prompts)
                        keys(['f', 'g', 'ret'])
                        time.sleep(0.3)
                        prompts = transcript().count('tunix$ ')
                        key('q')
                        wait_new('tunix$ ', prompts)
                        keys(list('echo') + ['spc'] + list('pager') + ['minus'] + list('quit') + ['ret'])
                        wait('\npager-quit\r\n')
                        def shell_text(text):
                            mapping = {' ': 'spc', '/': 'slash', '|': 'shift-backslash',
                                       "'": 'apostrophe', '\\': 'backslash', ';': 'semicolon',
                                       '=': 'equal', '[': 'bracket_left', ']': 'bracket_right',
                                       '$': 'shift-4', '(': 'shift-9', ')': 'shift-0',
                                       '+': 'shift-equal', '-': 'minus', '%': 'shift-5'}
                            keys([mapping.get(c, 'shift-' + c.lower() if c.isupper() else c) for c in text] + ['ret'])

                        shell_text("printf 'safe\\033[2Jtext\\n' | less")
                        time.sleep(0.3)
                        # The escaped input cannot execute its clear-screen command.
                        # less renders ESC as a highlighted '[' followed by '[2J'.
                        display_contains('safe')
                        display_contains('2Jtext')
                        prompts = transcript().count('tunix$ ')
                        key('q')
                        wait_new('tunix$ ', prompts)

                        # A single long source line wraps into bounded display
                        # lines. Force a complete read and check the visible cap.
                        shell_text("printf '%1400000s' x | less")
                        time.sleep(0.3)
                        key('shift-g')
                        wait('Input buffer limit reached; remaining data is not displayed')
                        prompts = transcript().count('tunix$ ')
                        key('q')
                        wait_new('tunix$ ', prompts)
                        # A snapshot piped to less must use /dev/tty for keys.
                        keys(list('dmesg') + ['spc', 'shift-backslash', 'spc'] + list('less') + ['ret'])
                        time.sleep(0.4)
                        display_contains('cpu=')
                        prompts = transcript().count('tunix$ ')
                        key('ctrl-c')
                        wait_new('tunix$ ', prompts)
                        keys(list('echo') + ['spc'] + list('pager') + ['minus'] + list('int') + ['ret'])
                        wait('\npager-int\r\n')
                        display_contains('pager-int')
                    if args.top and args.uefi:
                        # Clamp CUP to the last cell, paint it, then move home so
                        # the following shell prompt cannot scroll the marker.
                        symbols = {' ': 'spc', "'": 'apostrophe', 'X': 'shift-x',
                                   'H': 'shift-h', ';': 'semicolon', '[': 'bracket_left',
                                   chr(92): 'backslash'}
                        prompts = transcript().count('tunix$ ')
                        keys([symbols.get(c, c) for c in r"printf '\033[999;999HX\033[H'"] + ['ret'])
                        wait_new('tunix$ ', prompts)
                        display_contains('X', bottom_right=True)
                    if args.top:
                        keys(['t', 'o', 'p', 'ret'])
                        wait('top: sample 1')
                        display_contains('top: sample')
                        keys(['m', 'spc', 'p'])
                        stopped = transcript().count('TSTP')
                        prompts = transcript().count('tunix$ ')
                        key('ctrl-z')
                        wait_new('TSTP', stopped)
                        wait_new('tunix$ ', prompts)
                        entered = transcript().count('\x1b[?1049h')
                        keys(['f', 'g', 'ret'])
                        wait_new('\x1b[?1049h', entered)
                        prompts = transcript().count('tunix$ ')
                        key('q')
                        wait_new('tunix$ ', prompts)
                        keys(['e','c','h','o','spc','t','o','p','minus','q','ret'])
                        wait('\ntop-q\r\n')
                        keys(['t','o','p','ret'])
                        time.sleep(1.3)
                        prompts = transcript().count('tunix$ ')
                        key('ctrl-c')
                        wait_new('tunix$ ', prompts)
                        keys(['e','c','h','o','spc','t','o','p','minus','i','n','t','ret'])
                        wait('\ntop-int\r\n')
                        display_contains('top-int')
                    if args.busybox:
                        keys(['l', 's', 'spc', 'slash', 'b', 'i', 'n', 'spc', 'shift-backslash',
                              'spc', 'g', 'r', 'e', 'p', 'spc', 'b', 'u', 's', 'y', 'b', 'o', 'x', 'ret'])
                        wait('\nbusybox\r\n')
                        keys(['c', 'a', 't', 'ret'])
                        time.sleep(0.1)
                        stopped = transcript().count('TSTP')
                        prompts = transcript().count('tunix$ ')
                        key('ctrl-z')
                        wait_new('TSTP', stopped)
                        wait_new('tunix$ ', prompts)
                        resumed = transcript().count('\ncat\r\n')
                        keys(['f', 'g', 'ret'])
                        wait_new('\ncat\r\n', resumed)
                        time.sleep(0.1)
                        prompts = transcript().count('tunix$ ')
                        key('ctrl-c')
                        wait_new('tunix$ ', prompts)
                        # EOF exits with the last command status; clear cat's SIGINT status.
                        prompts = transcript().count('tunix$ ')
                        keys(['t', 'r', 'u', 'e', 'ret'])
                        wait_new('tunix$ ', prompts)
                    key('ctrl-d')
                    wait('init: BusyBox sh exited cleanly' if args.busybox else 'init: Bash exited cleanly')
                    print(transcript().strip())
                    passed = True
                    print('PASS: native ' + ('BusyBox job control' if args.busybox else 'Bash') + (' USB' if args.usb else ' PS/2') + ' commands, line editing, display and EOF/reaping')
                    return
                wait('keytest: ready>')
                if args.require_vfs_tests:
                    wait('userspace: VFS/devfs/descriptors passed')
                keys(['shift-h', 'e', 'l', 'l', 'x', 'backspace', 'o', 'comma',
                      'spc', 'caps_lock', 'w', 'caps_lock', 'o', 'r', 'l', 'd', 'shift-1', 'ret'])
                wait('keytest: received: Hello, World!')
                display_contains('keytest: received: Hello, World!')
                keys(['shift-minus', 'shift-minus', 't', 'e', 's', 't',
                      'shift-minus', 'shift-minus', 'ret'])
                wait('keytest: canonical partial ready')
                keys(['a', 'b', 'c', 'ret'])
                wait('keytest: empty EOF ready')
                key('ctrl-d')
                wait('keytest: data EOF ready')
                keys(['x', 'y', 'z', 'ctrl-d'])
                wait('keytest: queued EOF ready')
                keys(['a', 'ret', 'ctrl-d'])
                wait('keytest: abandoned direct read ready')
                keys(['a', 'ret'])
                wait('keytest: nested reader ready')
                keys(['b', 'ret'])
                wait('keytest: direct read expiry/reentrant signal passed')
                wait('keytest: direct reads/failed-copy preservation passed')
                wait('keytest: kill line ready')
                keys(['d', 'i', 's', 'c', 'a', 'r', 'd', 'ctrl-u', 'o', 'k', 'ret'])
                wait('keytest: raw character ready')
                key('shift-r')
                wait('keytest: raw NUL ready')
                key('ctrl-spc')
                wait('keytest: restarted read ready')
                time.sleep(0.15)  # Let the child interrupt the read before satisfying it.
                key('s')
                wait('tunix: VFS and PS/2 keyboard tests passed')
                print(transcript().strip())
                passed = True
                print('PASS: ' + ('USB' if args.usb else 'PS/2') + ' IRQ input, display rendering, canonical/raw reads and lifecycle')
            except Exception as error:
                log.seek(0)
                raise SystemExit(f'{error}\nQEMU:\n{log.read().decode(errors="replace")}\nSerial:\n{transcript()}') from error
            finally:
                if args.output:
                    args.output.mkdir(parents=True, exist_ok=True)
                    label = ('busybox' if args.busybox else 'keyboard') + '-' + args.iommu + ('-uefi' if args.uefi else '-bios')
                    (args.output / (label + '.serial')).write_text(transcript())
                    (args.output / (label + '.json')).write_text(json.dumps(dict(command=process.args,
                        image_sha256=hashlib.sha256(args.disk.read_bytes()).hexdigest(), usb=args.usb, passed=passed), indent=2)+'\n')
                if stream is not None:
                    stream.close()
                if connection is not None:
                    connection.close()
                if process.poll() is None:
                    process.terminate()
                    try:
                        process.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        process.kill()
                        process.wait()


if __name__ == '__main__':
    main()
