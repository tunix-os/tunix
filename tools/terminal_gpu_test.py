# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Verify a signed terminal renderer on a real virtio GPU output."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile
import time

from terminal_fixture import Keyboard, has_shell_prompt
from iommu_test import qmp_commands
from virtio_gpu_guest import qualify
from wayland_login_fixture import BootGreeterFixture


class ConsoleKeyboard(Keyboard):
    def key(self, code):
        self.command('send-key', {
            'keys': [{'type': 'qcode', 'data': key} for key in code.split('-')],
            'hold-time': 10,
        })
        time.sleep(.035)


def check_console(serial, control, trace, work, checkpoint, dump, strike, args):
    apps, production = bool(args.root), args.production
    deadline = time.monotonic() + 60
    keyboard = ConsoleKeyboard(control)
    greeter = BootGreeterFixture(control, serial, True) if apps else None
    cw, ch = strike[:2]

    def capture():
        snapshot = work / 'console.ppm'
        dump(snapshot)
        magic, dimensions, maximum, pixels = snapshot.read_bytes().split(b'\n', 3)
        width, height = map(int, dimensions.split())
        assert magic == b'P6' and maximum == b'255' and len(pixels) == width * height * 3
        return width, height, pixels

    def matches(expected=b"G3ABC", foreground=255):
        width, _, pixels = capture()
        for i, cp in enumerate(expected):
            start = 2 + (cp - 32) * cw * ch
            for y in range(ch):
                offset = (y * width + i * cw) * 3
                row = strike[start + y * cw:start + (y + 1) * cw]
                if pixels[offset:offset + cw * 3] != b''.join(bytes([(v * foreground + 127) // 255]) * 3 for v in row):
                    return False
        return True

    def expect(visible, *signature):
        until = time.monotonic() + 4
        while matches(*signature) != visible:
            if time.monotonic() >= until:
                raise RuntimeError(f'expected Fira Code signature visible={visible}')
            time.sleep(.002)

    verified_restart = False
    login_sent = False
    greeter_dismissed = False
    while True:
        text = re.sub(r'\x1b\[[0-9;]*m', '', serial.read_text(errors='replace'))
        if not production and not verified_restart and 'replacement GPU repainted terminal' in text:
            checkpoint()
            expect(True, b'G3KEEP')
            verified_restart = True
        if has_shell_prompt(text):
            break
        if apps and not login_sent and ' login: ' in text:
            keyboard.type_text('root\n')
            login_sent = True
        elif greeter and not greeter_dismissed and not login_sent and 'authenticated login' in text:
            # These checks exercise terminal-srv's physical VT. Use the
            # greeter's one-login text fallback on a default demo image.
            if greeter.label(capture()) == 'login:':
                keyboard.key('ctrl-alt-f12')
                greeter_dismissed = True
        if login_sent and text.rstrip().endswith('Password:'):
            keyboard.key('ret')
            time.sleep(.1)
        if time.monotonic() > deadline:
            raise RuntimeError(serial.read_text(errors='replace')[-3000:])
        time.sleep(.1)
    width, height, _ = capture()
    if (width, height) != args.boot_size:
        raise RuntimeError(f'login scanout is {width}x{height}, expected {args.boot_size}')

    def gtk_geometry():
        windows = subprocess.check_output(['xwininfo', '-root', '-tree'], text=True)
        for line in windows.splitlines():
            if work.name in line and '("qemu"' in line:
                match = re.search(r' (\d+)x(\d+)\+', line)
                if match:
                    return tuple(map(int, match.groups()))
        return (0, 0)

    def wait_geometry(size, menu):
        end = time.monotonic() + 5
        while time.monotonic() < end:
            if capture()[:2] == size and (not args.check_gtk_window or
                    gtk_geometry() == (size[0], size[1] + menu)):
                return
            time.sleep(.025)
        raise RuntimeError(f'expected scanout {size}, got {capture()[:2]}')
    if production:
        if b'console-test:' in serial.read_bytes():
            raise RuntimeError('unexpected qualification init in production image')
    else:
        if not verified_restart:
            raise RuntimeError("missing driver restart")
        if b"console-test: VT resize, foreground SIGWINCH and independent PTY passed" not in serial.read_bytes():
            raise RuntimeError("missing foreground resize qualification")
        log = serial.read_bytes()
        width, height, _ = capture()
        columns, rows = width // cw, height // ch
        if f'console-test: viewport {columns} columns {rows} rows'.encode() not in log:
            raise RuntimeError('TIOCGWINSZ disagrees with the visible cell grid')
        print(f'{width}×{height} scanout: {columns} columns × {rows} rows')
        timing = re.search(rb'console-test: 128 scroll lines, terminal CPU (\d+) ns, elapsed (\d+) ns', log)
        samples = re.findall(rb'console-metrics: batches=(\d+) damage-bytes=(\d+)', log[:timing.start()] if timing else b'')
        if not timing or len(samples) < 2:
            raise RuntimeError('missing scroll accounting')
        before, after = (tuple(map(int, pair)) for pair in samples[-2:])
        if after[0] <= before[0] or after[1] <= before[1]:
            raise RuntimeError('scroll workload produced no GPU submissions')
        print(f'128 scroll lines: {int(timing[1])/1e6:.2f} ms terminal CPU, '
              f'{after[0]-before[0]} submissions ({(after[0]-before[0])*1e9/int(timing[2]):.0f}/s), {after[1]-before[1]} damaged bytes')
    keyboard.type_text("printf '\\033[2J\\033[H\\033[97mG3ABC'\n")
    expect(True)
    # Measure an upper bound from issuing the VT key to observing the new
    # pixels; QMP injection and screendump latency are included.
    started = time.monotonic()
    keyboard.command('send-key', {'keys': [{'type': 'qcode', 'data': k} for k in ('alt', 'f2')], 'hold-time': 10})
    expect(False)
    print(f'VT key to observed screen change: {(time.monotonic()-started)*1000:.2f} ms (upper bound)')
    keyboard.key('alt-f1')
    expect(True)
    if apps:
        def wait(offset, predicate):
            until = time.monotonic() + 15
            while time.monotonic() < until:
                raw = serial.read_bytes()[offset:].decode(errors='replace')
                if predicate(raw):
                    return
                time.sleep(.05)
            raise RuntimeError('application timed out: ' + raw[-500:])

        start = serial.stat().st_size
        keyboard.type_text("/usr/bin/vim -Nu NONE -i NONE /tmp/g3-vim\n")
        wait(start, lambda s: 'g3-vim' in s)
        keyboard.type_text(":call writefile([printf('%dx%d', &columns, &lines)], '/tmp/vim-size')\n")
        keyboard.type_text('iGPUVIM')
        expect(True, b'GPUVIM', 170)
        keyboard.key('esc')
        if args.modeset:
            menu = gtk_geometry()[1] - height if args.check_gtk_window else 0
            if not 0 <= menu < 100:
                raise RuntimeError(f'unexpected GTK client size {gtk_geometry()} for {(width, height)}')
            wait_geometry((width, height), menu)
            other = (1280, 720) if args.boot_size == (1920, 1080) else (1920, 1080)
            actual = args.boot_size
            expected = []
            modes = (other, args.boot_size) if args.virgl else (other, (3840, 2160), args.boot_size)
            for i, (w, h) in enumerate(modes):
                refused = not args.virgl and i == 1
                cmd = f'/bin/displayctl set {w}x{h}'
                keyboard.type_text(f":call system('{cmd}')\n")
                keyboard.type_text(f":let g:mode_error = v:shell_error\n")
                if not refused:
                    actual = (w, h)
                wait_geometry(actual, menu)
                expect(True, b'GPUVIM', 170)
                keyboard.type_text(f":call writefile([printf('MODE{i}=%d:%dx%d', g:mode_error, &columns, &lines)], '/tmp/modes', 'a')\n")
                expected.append(f'MODE{i}={int(refused)}:{actual[0]//cw}x{actual[1]//ch}')
        keyboard.type_text(':q!\n')
        start = serial.stat().st_size
        if args.modeset:
            keyboard.type_text('cat /tmp/modes\n')
            wait(start, lambda s: all(line in s for line in expected))
            print('Vim mode results: ' + ', '.join(expected), flush=True)
        keyboard.type_text('cat /tmp/vim-size\n')
        grid = f'{width // cw}x{height // ch}'
        wait(start, lambda s: grid in s)
        print(f'Vim reports {grid} columns × rows')
        start = serial.stat().st_size
        keyboard.type_text('/usr/bin/htop\n')
        wait(start, lambda s: 'PID' in s and 'F2' in s)
        start = serial.stat().st_size
        keyboard.key('f2')
        wait(start, lambda s: 'Meters' in s and 'Display options' in s)
        # Locate the colored title in the real frame. Select the two ramp
        # endpoints from its first glyph; foreground/background vary by theme.
        def setup_visible():
            width, height, pixels = capture()
            word = b'Meters'
            masks = [strike[2 + (cp - 32)*cw*ch:2 + (cp - 31)*cw*ch] for cp in word]
            off, on = masks[0].index(0), masks[0].index(255)
            cache = {}
            for y in range(height // ch):
                for x in range(width // cw - len(word) + 1):
                    base = (y * ch * width + x * cw) * 3
                    def color_at(index):
                        return base + (index // cw * width + index % cw) * 3
                    lo, hi = color_at(off), color_at(on)
                    bg, fg = pixels[lo:lo+3], pixels[hi:hi+3]
                    if bg == fg:
                        continue
                    key = bg, fg
                    if key not in cache:
                        ramp = [bytes((v*a + u*(255-a) + 127)//255 for u, v in zip(bg, fg))
                                for a in range(256)]
                        cache[key] = [b''.join(ramp[a] for glyph in masks for a in glyph[r*cw:(r+1)*cw])
                                      for r in range(ch)]
                    if all(pixels[base+r*width*3:base+r*width*3+len(row)] == row
                           for r, row in enumerate(cache[key])):
                        return True
            return False
        until = time.monotonic() + 4
        while not setup_visible():
            if time.monotonic() > until:
                raise RuntimeError('htop Setup text missing from scanout')
        keyboard.key('f10')
        keyboard.key('f10')
    if 'virtio_gpu_cmd_res_flush' not in trace.read_text():
        raise RuntimeError('no hardware presents')
    print('Interactive Fira Code scanout and VT switch verified')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    for field in ('qemu', 'code', 'vars', 'image', 'vendor', 'strike'):
        parser.add_argument('--' + field, required=True)
    parser.add_argument('--affinity-report', type=Path, help='pin both vCPUs on one LLC and record host placement')
    parser.add_argument('--modeset', action='store_true', help='test live resolution changes in Vim')
    parser.add_argument('--check-gtk-window', action='store_true', help='also verify GTK client size on X11')
    parser.add_argument('--boot-size', type=lambda size: tuple(map(int, size.split('x'))), default=(1920, 1080))
    parser.add_argument('--virgl', action='store_true')
    parser.add_argument('--display', help='QEMU frontend; gtk exercises window-size feedback')
    parser.add_argument('--production', action='store_true', help='boot without the qualification init')
    parser.add_argument('--root', help='AHCI demo root with Vim and htop; uses a temporary snapshot')
    args = parser.parse_args()
    if args.modeset and (not args.production or not args.root):
        parser.error('--modeset requires --production and --root')
    if args.check_gtk_window and not (args.display or '').startswith('gtk'):
        parser.error('--check-gtk-window requires --display gtk')
    strike = Path(args.strike).read_bytes()
    with tempfile.TemporaryDirectory() as work:
        qualify(args, Path(work), lambda *params: check_console(*params, strike, args))
