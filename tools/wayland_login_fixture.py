# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise production display policy from authenticated physical foreground jobs."""
import tempfile
import time
from pathlib import Path

from iommu_test import qmp_commands
from login_fixture import LoginFixture
from terminal_fixture import Keyboard, has_shell_prompt


class GraphicalLoginFixture(LoginFixture):
    def __init__(self, qmp, serial, uefi):
        super().__init__(qmp, serial, uefi)

        def inject(_name, arguments):
            chord = arguments['command-line'].split()[1]
            qmp_commands(qmp, [('send-key', {'hold-time': 10, 'keys': [
                {'type': 'qcode', 'data': key} for key in chord.split('-')
            ]})])

        self.keyboard = Keyboard(qmp, command=inject)

    def expect_output(self, graphical):
        # Check the compositor's background across the whole scanout. A page
        # of terminal text can include similar individual pixel values.
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / 'output.ppm'
            deadline = time.monotonic() + 8
            while time.monotonic() < deadline:
                qmp_commands(self.qmp, [('screendump', {'filename': str(capture)})])
                _, _, _, pixels = capture.read_bytes().split(b'\n', 3)
                if (pixels.count(bytes((24, 32, 48))) > len(pixels) // 8) == graphical:
                    return
                time.sleep(.05)
        raise RuntimeError('physical output failed to switch to ' + ('Wayland' if graphical else 'text'))

    def tick(self, text):
        if self.done:
            return
        phases = [
            ('Administrator name: ', 'tester'),
            ('New password: ', self.password),
            ('Retype password: ', self.password),
            (' login: ', 'tester'),
            ('Password: ', self.password),
        ]
        if self.stage < len(phases):
            self.advance(text, *phases[self.stage])
            return
        observed = text[self.after:].replace('\r', '')
        prompt = has_shell_prompt(observed)

        def command(value):
            self.after = len(text)
            self.keyboard.type_text(value + '\n')
            self.stage += 1

        if self.stage == 5 and prompt:
            command("startwayland -- /bin/sh -c 'echo graphical-user:$USER; echo graphical-lang:$LANG'; echo wl-exit:$?")
        elif self.stage == 6 and prompt:
            if '\ngraphical-user:tester\n' not in observed or '\nwl-exit:0\n' not in observed:
                raise RuntimeError('user compositor launch failed: ' + observed)
            if 'graphical-lang:C.UTF-8' not in observed.splitlines():
                raise RuntimeError('graphical login locale mismatch: ' + observed)
            command('startwayland -- /bin/true >/tmp/background-wl 2>&1 & wait $!; echo bg:$?; cat /tmp/background-wl')
        elif self.stage == 7 and prompt:
            if '\nbg:1\n' not in observed or 'local seat' not in observed:
                raise RuntimeError('background launch admission mismatch: ' + observed)
            command('/usr/bin/wayland-session-test; echo admission:$?')
            self.stage = 20
        elif self.stage == 20 and prompt:
            if 'admission:0' not in observed.splitlines():
                raise RuntimeError('fork or detached session acquired the seat: ' + observed)
            command('startwayland -- /usr/bin/wayland-session-test cede; echo revoked:$?')
        elif self.stage == 21 and prompt:
            # A forced withdrawal can beat the compositor's orderly output
            # close. Either status is valid; the probe itself never exits on
            # success, and reports 77 if it could not transfer the foreground.
            if ('Tunix Wayland compositor ready' not in observed or 'cede foreground:' in observed or
                    not {'revoked:0', 'revoked:1'}.intersection(observed.splitlines())):
                raise RuntimeError('foreground revocation failed: ' + observed)
            # Forced foreground withdrawal can return the serial shell prompt
            # before display-srv has restored the physical text seat.
            self.expect_output(False)
            command('passwd root')
            self.stage = 8
        elif self.stage == 8:
            self.advance(text, 'Administrator password: ', self.password)
        elif self.stage == 9:
            self.advance(text, 'New password: ', 'fixture-root-phrase')
        elif self.stage == 10:
            self.advance(text, 'Retype password: ', 'fixture-root-phrase')
        elif self.stage == 11 and prompt:
            self.after = len(text)
            self.keyboard.key('alt-f2')
            self.stage += 1
        elif self.stage == 12:
            self.advance(text, ' login: ', 'root')
        elif self.stage == 13:
            self.advance(text, 'Password: ', 'fixture-root-phrase')
        elif self.stage == 14 and prompt:
            command("startwayland -- /bin/sh -c 'echo graphical-user:$USER; exec weston-simple-shm'; echo wl-exit:$?")
        elif self.stage == 15 and '\ngraphical-user:root\n' in observed:
            self.after = len(text)
            self.expect_output(True)
            self.keyboard.key('ctrl-alt-f12')
            self.expect_output(False)
            self.keyboard.key('ctrl-alt-f12')
            self.expect_output(True)
            self.keyboard.key('ctrl-alt-backspace')
            self.stage += 1
        elif self.stage == 16 and prompt:
            if 'wl-exit:0' not in observed.splitlines():
                raise RuntimeError('graphical logout failed: ' + observed)
            command('displayctl modes && displayctl set-mode 0 && '
                    'startwayland -- /usr/bin/wayland-scene-test --output 1920x1080 && '
                    'displayctl set 1280x720 && '
                    'startwayland -- /usr/bin/wayland-scene-test --output 1280x720 && '
                    'displayctl set 1920x1080; echo output-status:$?')
            self.stage = 27
        elif self.stage == 27 and prompt:
            required = {'0: 1920x1080 current preferred', 'Wayland output 1920x1080 scale=1 passed',
                        'Wayland output 1280x720 scale=1 passed', 'output-status:0'}
            if not required <= set(observed.splitlines()):
                raise RuntimeError('native Wayland output mode qualification failed: ' + observed)
            command('startwayland -- /usr/bin/wayland-session-test kill-compositor; echo crash:$?')
            self.stage = 22
        elif self.stage == 22 and prompt:
            if 'fixture: killing active compositor' not in observed or 'crash:137' not in observed.splitlines():
                raise RuntimeError('compositor crash recovery failed: ' + observed)
            self.expect_output(False)
            command('startwayland -- /usr/bin/wayland-session-test kill-policy; echo policy:$?')
        elif self.stage == 23 and prompt and 'display policy restarted; text VT restored' in observed:
            if 'fixture: killing active display policy' not in observed or 'policy:77' in observed.splitlines():
                raise RuntimeError('policy crash recovery failed: ' + observed)
            self.expect_output(False)
            command('startwayland -- /bin/true; echo replacement:$?')
        elif self.stage == 24 and prompt:
            if 'replacement:0' not in observed.splitlines():
                raise RuntimeError('replacement policy did not grant output: ' + observed)
            command('startwayland -- /usr/bin/wayland-session-test kill-suspended-policy; echo suspended:$?')
        elif self.stage == 25 and 'fixture: switch to text before policy kill' in observed:
            self.expect_output(True)
            self.keyboard.key('ctrl-alt-f12')
            self.expect_output(False)
            self.stage += 1
        elif self.stage == 26 and prompt and 'display policy restarted; text VT restored' in observed:
            if 'suspended:77' in observed.splitlines():
                raise RuntimeError('suspended policy release failed: ' + observed)
            self.after = len(text)
            self.keyboard.key('alt-f1')
            self.keyboard.type_text('echo original-user:$USER\n')
            self.stage = 17
        elif self.stage == 17 and prompt and '\noriginal-user:tester\n' in observed:
            self.done = True

    def report(self):
        return dict(physical_sessions=['tester', 'root'], background_refused=True, detached_refused=True, foreground_revoked=True, vt_switch_pixels=True, text_restored=True, compositor_crash=True, policy_restart=True, suspended_policy_restart=True, output_modes=['1920x1080', '1280x720'])


class BootGreeterFixture(GraphicalLoginFixture):
    """Drive the rendered prompt, including a rejected password and logout."""
    def __init__(self, qmp, serial, uefi, *, apps=False):
        super().__init__(qmp, serial, uefi)
        self.apps = apps

    def label(self, frame=None):
        import re
        if not hasattr(self, 'glyphs'):
            font = Path(__file__).resolve().parents[1] / 'include/tunix/font8x8.h'
            self.glyphs = {}
            for line in font.read_text().splitlines():
                scalar = re.search(r'U\+([0-9A-Fa-f]+)', line)
                glyph = re.findall(r'0x([0-9A-Fa-f]{2})', line.split('//')[0])
                if scalar and len(glyph) == 8 and 32 <= int(scalar[1], 16) < 127:
                    self.glyphs[bytes(int(v, 16) for v in glyph)] = chr(int(scalar[1], 16))
        if frame is None:
            with tempfile.TemporaryDirectory() as directory:
                capture = Path(directory) / 'output.ppm'
                qmp_commands(self.qmp, [('screendump', {'filename': str(capture)})])
                _, size, _, pixels = capture.read_bytes().split(b'\n', 3)
            width, _ = map(int, size.split())
        else:
            width, _, pixels = frame
        if pixels[-3:] != bytes(3):
            return ''
        label = ''
        for x in range(0, width - 7, 8):
            rows = bytes(sum((pixels[3 * ((2 * row) * width + x + col)] == 0xff) << col
                             for col in range(8)) for row in range(8))
            label += self.glyphs.get(rows, '?')
        return label.rstrip()

    def terminal_ink(self, background=(0, 0, 0)):
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / 'output.ppm'
            qmp_commands(self.qmp, [('screendump', {'filename': str(capture)})])
            _, size, _, pixels = capture.read_bytes().split(b'\n', 3)
        width, height = map(int, size.split())
        self.viewport = (width, height)
        return pixels[-3:] == bytes(background) and sum(64 <= value <= 170
            for value in pixels[:3 * width * min(height, 120):3]) > 250

    def verify_unicode_and_echo(self, *, switch_vt=False, loaded=False):
        """Compare actual composed, decomposed and wide glyph pixels, then time PTY echo."""
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / 'output.ppm'

            def cell(col, row_index=0):
                qmp_commands(self.qmp, [('screendump', {'filename': str(capture)})])
                _, size, _, pixels = capture.read_bytes().split(b'\n', 3)
                width, _ = map(int, size.split())
                start = row_index * 16
                return tuple(pixels[3 * (row * width + col * 8):3 * (row * width + col * 8 + 8)]
                             for row in range(start, start + 16))

            def wait_until(col, predicate, row_index=0):
                deadline = time.monotonic() + 3
                while time.monotonic() < deadline:
                    sample = cell(col, row_index)
                    if predicate(sample):
                        return sample
                    time.sleep(.002)
                raise RuntimeError(f'tvvt glyph did not change at column {col}')

            ink = lambda sample: any(any(row) for row in sample)
            if loaded:
                wait_until(0, ink, row_index=4)
            composed = wait_until(0, ink)
            if composed != cell(2) or ink(cell(1)) or ink(cell(3)) or not ink(cell(5)):
                raise RuntimeError('tvvt Unicode cell layout did not match the precomposed and wide glyphs')
            blank = cell(6)
            if ink(blank):
                raise RuntimeError('tvvt wide glyph ran into the next cell')
            samples = []
            for _ in range(8):
                started = time.monotonic_ns()
                qmp_commands(self.qmp, [('send-key', {'keys': [{'type': 'qcode', 'data': 'a'}],
                                                       'hold-time': 10})])
                wait_until(6, ink)
                samples.append(round((time.monotonic_ns() - started) / 1e6, 3))
                self.keyboard.key('backspace')
                wait_until(6, lambda sample: sample == blank)
            if switch_vt:
                self.keyboard.key('ctrl-alt-f12')
                wait_until(0, lambda sample: sample != composed)
                self.keyboard.key('ctrl-alt-f12')
                wait_until(0, lambda sample: sample == composed)
            return samples

    def mouse(self, *, movement=None, button=None, down=None):
        events = []
        if movement:
            events.extend({'type': 'rel', 'data': {'axis': axis, 'value': value}}
                          for axis, value in zip(('x', 'y'), movement) if value)
        if button:
            events.append({'type': 'btn', 'data': {'button': button, 'down': down}})
        qmp_commands(self.qmp, [('input-send-event', {'events': events})])
        time.sleep(.03)

    def copy_unicode_line(self):
        # Move from the center of the scanout to row zero, then select
        # through the continuation cell of the CJK glyph.
        for _ in range(10):
            self.mouse(movement=(-100, -100))
        self.mouse(button='left', down=True)
        self.mouse(movement=(40, 0))
        self.mouse(button='left', down=False)
        self.mouse(button='middle', down=True)
        self.mouse(button='middle', down=False)
        self.keyboard.key('ret')
        for _ in range(4):
            self.mouse(movement=(100, 90))

    def exercise_color_and_history(self):
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / 'output.ppm'

            def wait_pixels(passed, description):
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    qmp_commands(self.qmp, [('screendump', {'filename': str(capture)})])
                    _, dimensions, _, pixels = capture.read_bytes().split(b'\n', 3)
                    if passed(int(dimensions.split()[0]), pixels):
                        return
                    time.sleep(.02)
                raise RuntimeError(f'terminal pixels did not match {description}')

            self.keyboard.type_text(
                "test \"$COLORTERM\" = truecolor && "
                "printf '\\033[48;2;19;34;50m\\033[2J\\033[H \\033[38:2::201:104:77;7m "
                "\\033[27;39m\\360\\237\\230\\201\\342\\235\\244\\357\\270\\217"
                "\\342\\235\\244\\357\\270\\216\\033[0m'; read -r reply\n")

            def pixel(width, pixels, x, y):
                offset = (width * y + x) * 3
                return pixels[offset:offset + 3]

            background = bytes((19, 34, 50))
            pointer = bytes((242, 242, 242))

            def truecolor_visible(width, pixels):
                if pixels[:3] != background or pixels[24:27] != bytes((201, 104, 77)):
                    return False
                # The wide face contains yellow pixels. Only the first heart
                # requests emoji presentation, so the next stays monochrome.
                def inside(start, end, match):
                    return any(match(*pixel(width, pixels, x, y))
                               for y in range(16) for x in range(start, end))

                return (inside(16, 32, lambda r, g, b: r > 170 and g > 125 and b < 100)
                        and inside(32, 40, lambda r, g, b: r > 130 and g < 85 and b < 85)
                        and inside(40, 48, lambda r, g, b: r == g == b and r >= 70)
                        and not inside(40, 48, lambda r, g, b: r > 130 and g < 85 and b < 85))

            wait_pixels(truecolor_visible, '24-bit colors and both emoji presentations')
            for _ in range(6):
                self.mouse(movement=(-100, -100))
            self.mouse(movement=(100, 100))

            def arrow_visible(width, pixels, x):
                return (all(pixel(width, pixels, x + dx, 100 + dy) == pointer
                            for dx, dy in ((0, 0), (5, 0), (8, 8)))
                        and pixel(width, pixels, x, 108) == background
                        and pixel(width, pixels, x, 99) == bytes(3))

            wait_pixels(lambda width, pixels: arrow_visible(width, pixels, 100), 'up-left pointer')
            self.mouse(movement=(24, 0))
            wait_pixels(lambda width, pixels: arrow_visible(width, pixels, 124)
                        and pixel(width, pixels, 100, 100) == background, 'pointer damage after movement')
            self.keyboard.key('ret')

            self.keyboard.type_text(
                "unset COLORTERM LS_COLORS; "
                "printf '\\033[H\\033[2J\\033[48;5;196m \\033[48;5;46m \\033[0m\\n'; "
                "ls --color=auto -d /usr/bin; read -r reply\n")

            def colors_visible(width, pixels):
                if pixels[:3] != bytes((255, 0, 0)) or pixels[24:27] != bytes((0, 255, 0)):
                    return False
                # GNU ls uses bold blue for the directory on the second row.
                return any(b > 2 * r and b > 2 * g and b > 60
                           for y in range(16, 32) for x in range(32)
                           for r, g, b in [pixels[3 * (width * y + x):3 * (width * y + x) + 3]])

            wait_pixels(colors_visible, 'indexed backgrounds and GNU ls color')
            self.keyboard.key('ret')
            self.keyboard.type_text('wayland-session-test scrollback\n')
            rows = self.viewport[1] // 16

            def wait_row(row):
                expected = bytes((80 + (row >> 16), (row >> 8) & 255, row & 255))
                wait_pixels(lambda _width, pixels: pixels[:3] == expected, f'scrollback row {row}')

            last = 2 * rows + 1
            wait_row(last)
            self.mouse(button='wheel-up', down=True)
            self.mouse(button='wheel-up', down=False)
            wait_row(last - 1)
            self.mouse(button='wheel-down', down=True)
            self.mouse(button='wheel-down', down=False)
            wait_row(last)
            # Release and press Shift on each step. Modifier presses alone
            # must not move the viewport back to the live prompt.
            for chord, row in [('shift-pgup', rows + 1), ('shift-pgup', 1),
                               ('shift-pgdn', rows + 1), ('shift-pgdn', last)]:
                self.keyboard.key(chord)
                wait_row(row)
            self.keyboard.key('ret')

    def exercise_apps(self):
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / 'output.ppm'

            def rectangle(x, y, columns, rows):
                qmp_commands(self.qmp, [('screendump', {'filename': str(capture)})])
                _, dimensions, _, pixels = capture.read_bytes().split(b'\n', 3)
                stride = int(dimensions.split()[0]) * 3
                return b''.join(pixels[stride * i + x * 3:stride * i + (x + columns) * 3]
                                for i in range(y, y + rows))

            def wait_change(x, y, columns, rows, before, minimum):
                deadline = time.monotonic() + 5
                while time.monotonic() < deadline:
                    frame = rectangle(x, y, columns, rows)
                    if sum(a != b for a, b in zip(before, frame)) >= minimum:
                        return
                    time.sleep(.02)
                raise RuntimeError('terminal application did not change the expected screen area')

            def wait_corner(color):
                deadline = time.monotonic() + 5
                while rectangle(0, 0, 1, 1) != color:
                    if time.monotonic() >= deadline:
                        raise RuntimeError('terminal application did not return to the shell')
                    time.sleep(.02)

            _, height = self.viewport
            bottom = rectangle(0, height - 24, 320, 16)
            self.keyboard.type_text(
                "printf 'one\\ntwo\\nthree\\n' >/tmp/tvvt-vim; "
                "vim -n -i NONE /tmp/tvvt-vim; printf '\\033[H\\033[48;5;46m \\033[0m'\n")
            wait_change(0, height - 24, 320, 16, bottom, 50)
            for _ in range(10):
                self.mouse(movement=(-100, -100))
            self.mouse(movement=(5, 37))
            self.mouse(button='left', down=True)
            self.mouse(button='left', down=False)
            self.keyboard.type_text(":call writefile([getline('.')], '/tmp/tvvt-vim-result')\n:qa!\n")
            self.mouse(movement=(100, 100))
            wait_corner(bytes((0, 255, 0)))
            self.keyboard.type_text(
                "htop; echo $? >/tmp/tvvt-htop-status; printf '\\033[H\\033[48;5;196m \\033[0m'\n")
            # Wait for htop's colored function-key bar, which appears only
            # after curses has enabled its keypad and consumed startup input.
            footer = (0, height // 16 * 16 - 16, 320, 16)
            deadline = time.monotonic() + 5
            while True:
                frame = rectangle(*footer)
                if sum(frame[i] != frame[i + 1] or frame[i + 1] != frame[i + 2]
                       for i in range(0, len(frame), 3)) > 1500:
                    break
                if time.monotonic() >= deadline:
                    raise RuntimeError('htop function-key bar never appeared')
                time.sleep(.02)
            before = rectangle(0, 64, 256, 160)
            self.keyboard.key('f2')
            wait_change(0, 64, 256, 160, before, 3500)
            self.keyboard.key('esc')
            self.keyboard.key('f10')
            wait_corner(bytes((255, 0, 0)))

    def tick(self, text):
        if self.done or 'signed account service ready' not in text:
            return
        phases = [('Administrator name:', 'tester'), ('New password:', self.password),
                  ('Retype password:', self.password), ('login:', 'tester'),
                  ('Password:', 'incorrect'), ('login:', 'tester'), ('Password:', self.password)]
        if self.stage < len(phases):
            label, value = phases[self.stage]
            if self.label().endswith(label):
                self.keyboard.type_text(value + '\n')
                self.stage += 1
        elif self.stage == 7 and 'Tunix Wayland compositor ready' in text:
            if self.terminal_ink():
                self.keyboard.type_text(
                    "printf '\\033[?25l\\033[H\\033[2J\\303\\251 e\\314\\201 \\347\\225\\214'; "
                    "read -r line; printf '%s' \"$line\" > /tmp/tvvt-selection\n")
                self.echo_ms = self.verify_unicode_and_echo(switch_vt=True)
                self.copy_unicode_line()
                self.keyboard.type_text('wayland-session-test echo-load\n')
                self.echo_load_ms = self.verify_unicode_and_echo(loaded=True)
                self.keyboard.key('ctrl-c')
                self.keyboard.type_text(
                    "printf '\\033[?1006;1000h'; read -r mouse; "
                    "printf '%s' \"$mouse\" > /tmp/tvvt-mouse; printf '\\033[?1006;1000l'\n")
                time.sleep(.15)
                self.mouse(button='left', down=True)
                self.mouse(button='left', down=False)
                self.keyboard.key('ret')
                self.exercise_color_and_history()
                if self.apps:
                    self.exercise_apps()
                self.keyboard.type_text('wayland-session-test tty-size > /tmp/tvvt-size; echo "$USER" >> /tmp/tvvt-size; exit\n')
                self.stage += 1
        elif self.stage == 8 and self.label().endswith('login:'):
            if self.password in text:
                raise RuntimeError('greeter emitted test password')
            # Other VTs retain their normal text login and can administer the machine.
            self.keyboard.key('ctrl-alt-f12')
            self.keyboard.key('alt-f2')
            self.after = len(text)
            self.stage += 1
        elif self.stage == 9:
            self.advance(text, ' login: ', 'tester')
        elif self.stage == 10:
            self.advance(text, 'Password: ', self.password)
        elif self.stage == 11 and has_shell_prompt(text[self.after:]):
            self.after = len(text)
            self.keyboard.type_text(
                "printf 'tvvt-result:'; tr '\\n' ' ' < /tmp/tvvt-size; echo; "
                "printf 'tvvt-mouse:'; cat /tmp/tvvt-mouse; echo; "
                "test \"$(cat /tmp/tvvt-selection)\" = \"$(printf '\\303\\251 \\303\\251 \\347\\225\\214')\" && echo tvvt-selection-ok"
                + ('; test "$(cat /tmp/tvvt-vim-result)" = three && echo tvvt-vim-ok; '
                   'test "$(cat /tmp/tvvt-htop-status)" = 0 && echo tvvt-htop-ok' if self.apps else '') + '\n')
            self.stage += 1
        elif self.stage == 12 and has_shell_prompt(text[self.after:]):
            if not any(line.startswith('tvvt-result:') and line.rstrip().endswith(' tester')
                       for line in text[self.after:].splitlines()):
                raise RuntimeError('wrong graphical PTY geometry or login identity: ' + text[self.after:])
            result = next(line for line in text[self.after:].splitlines() if line.startswith('tvvt-result:'))
            self.geometry = list(map(int, result.split(':', 1)[1].split()[:2]))
            width, height = self.viewport
            if self.geometry != [height // 16, width // 8]:
                raise RuntimeError(f'unexpected {width}x{height} PTY geometry {self.geometry}')
            if '[<0;' not in text[self.after:] or 'tvvt-mouse:' not in text[self.after:]:
                raise RuntimeError('HID click did not reach the application PTY as an SGR event')
            if 'tvvt-selection-ok' not in text[self.after:].splitlines():
                raise RuntimeError('selection and paste did not preserve composed and wide text')
            if self.apps and not {'tvvt-vim-ok', 'tvvt-htop-ok'} <= set(text[self.after:].splitlines()):
                raise RuntimeError('Vim mouse or htop function-key check failed: ' + text[self.after:])
            self.after = len(text)
            self.keyboard.type_text('startwayland -- /usr/bin/tvvtt\n')
            self.stage += 1
        elif (self.stage == 13 and 'Tunix Wayland compositor ready' in text[self.after:] and
              self.terminal_ink()):
            # Explicit client selection uses the compositor's regular repaint
            # timer. Compare the same PTY workload on the same output.
            self.keyboard.type_text(
                "printf '\\033[?25l\\033[H\\033[2J\\303\\251 e\\314\\201 \\347\\225\\214'; read line\n")
            self.echo_fixed_ms = self.verify_unicode_and_echo()
            self.after = len(text)
            self.keyboard.key('ctrl-c')
            self.keyboard.type_text('exit\n')
            self.stage += 1
        elif self.stage == 14 and has_shell_prompt(text[self.after:]):
            self.after = len(text)
            self.keyboard.type_text(
                "mkdir -p .config/tvvt; printf 'background=#102030\\ncursor=block\\nblink=0\\n' "
                "> .config/tvvt/config; startwayland\n")
            self.stage += 1
        elif (self.stage == 15 and 'Tunix Wayland compositor ready' in text[self.after:] and
              self.terminal_ink(background=(16, 32, 48))):
            self.after = len(text)
            self.keyboard.type_text('exit\n')
            self.stage += 1
        elif self.stage == 16 and has_shell_prompt(text[self.after:]):
            self.done = True

    def report(self):
        return dict(graphical_firstboot=True, wrong_password_refused=True, session_started=True,
                    fresh_greeter_after_logout=True, text_vt_login=True,
                    graphical_pty=self.geometry, authenticated_shell=True, user_appearance=True,
                    unicode_pixels=True, mouse_sgr=True, unicode_selection=True,
                    color_auto=True, indexed_color=True, truecolor=True, emoji=True, pointer_arrow=True,
                    usb_wheel=True, keyboard_scrollback=True, vt_resume=True, qmp_pty_echo_ms=self.echo_ms,
                    qmp_pty_echo_load_ms=self.echo_load_ms, qmp_pty_echo_fixed_ms=self.echo_fixed_ms,
                    **(dict(vim_mouse=True, htop_setup=True) if self.apps else {}))
