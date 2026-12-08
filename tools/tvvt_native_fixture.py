"""Qualify the direct wlroots desktop from an authenticated foreground VT."""
import re
import subprocess
import time

from iommu_test import qmp_commands
from terminal_fixture import has_shell_prompt
from wayland_login_fixture import GraphicalLoginFixture


class NativeDesktopFixture(GraphicalLoginFixture):
    panels = {'gtk': ('/usr/bin/tvvt-gtk-probe', (56, 160, 122)),
              'waybar': ('/usr/bin/waybar', (31, 38, 48))}

    def __init__(self, qmp, serial, uefi, work, renderer, panel, measure, *, apps=False):
        super().__init__(qmp, serial, uefi)
        self.work = work
        self.renderer = renderer
        self.panel = panel
        self.measure = measure
        self.apps = apps
        self.htop_cycles = 0
        self.capture_path = serial.with_suffix('.desktop-failed.ppm')
        self.latency = {}
        self.idle_presents = None

    def frame(self):
        if self.renderer == 'egl':
            capture = self.work / 'desktop-native.png'
            subprocess.run(['vncdo', '-t', '5', '--nocursor', '-s',
                            str(self.work / 'graphics.sock'), 'capture', str(capture)],
                           check=True, stdout=subprocess.DEVNULL)
            ppm = subprocess.check_output(['convert', str(capture), '-depth', '8', 'ppm:-'])
        else:
            capture = self.work / 'desktop-native.ppm'
            qmp_commands(self.qmp, [('screendump', {'filename': str(capture)})])
            ppm = capture.read_bytes()
        _, size, _, pixels = ppm.split(b'\n', 3)
        width, height = map(int, size.split())
        return width, height, pixels

    def expect(self, rgb, *, visible=True, panel=False, timeout=8, minimum=None):
        deadline = time.monotonic() + timeout
        match = bytes(rgb)
        while time.monotonic() < deadline:
            width, height, pixels = self.frame()
            # Check a substantial solid area, or the top 50 rows for a panel.
            scope = pixels[:width * 50 * 3] if panel else pixels
            pixels_needed = minimum if minimum is not None else width * 4 if panel else width * height // 12
            if (scope.count(match) > pixels_needed) == visible:
                return time.monotonic()
            time.sleep(.015)
        self.capture_path.write_bytes(f'P6\n{width} {height}\n255\n'.encode() + pixels)
        raise RuntimeError(f'native desktop {width}x{height} did not show expected color {rgb}')

    def button(self, name):
        def event(down):
            return {'type': 'btn', 'data': {'down': down, 'button': name}}
        qmp_commands(self.qmp, [('input-send-event', {'events': [event(True)]})])
        time.sleep(.035)
        qmp_commands(self.qmp, [('input-send-event', {'events': [event(False)]})])

    def expect_clock(self):
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            width, _, pixels = self.frame()
            edge = b''.join(pixels[(row * width + width - 260) * 3:(row + 1) * width * 3]
                            for row in range(32))
            if sum(min(edge[i:i + 3]) > 160 for i in range(0, len(edge), 3)) > 20:
                return
            time.sleep(.03)
        raise RuntimeError('Waybar did not paint clock text')

    def check_terminal_damage(self):
        first, second = (71, 133, 219), (226, 93, 71)
        shades = ' '.join("'" + ';'.join(map(str, rgb)) + "'"
                          for rgb in (first, second, first, second, first))
        # No echo or visible cursor changes. Each buffer can already hold its
        # previous patch when that color is needed on the current front again.
        self.keyboard.type_text(
            "printf '\\033[?25l'; "
            f"for shade in {shades}; do "
            "printf '\\033[12;10H\\033[48;2;%sm    \\033[0m' \"$shade\"; "
            "read -r -s step; done; printf '\\033[?25h'\n")
        for rgb in (first, second, first, second, first):
            self.expect(rgb, minimum=128)
            self.keyboard.key('ret')

    def check_htop(self, cycles=4):
        color = (47, 83, 127)
        rounds = ' '.join(str(number) for number in range(cycles))
        # Hold the shell at read after htop exits. A zsh prompt repaint or a
        # second clear would otherwise cover stale pixels from the alt screen.
        self.keyboard.type_text(
            f"for cycle in {rounds}; do printf '\\033[48;2;47;83;127m\\033[2J\\033[H\\033[0m'; "
            'read -r step; htop; read -r step; done\n')
        for _ in range(cycles):
            self.expect(color)
            self.keyboard.key('ret')
            self.expect(color, visible=False)
            self.keyboard.key('f2')
            time.sleep(.17)
            self.keyboard.key('f10')
            self.keyboard.key('q')
            self.expect(color)
            self.htop_cycles += 1
            self.keyboard.key('ret')

    def check_waybar(self, window):
        # Move to the first task button near the upper-left origin. The USB
        # relative device accepts signed eight-bit displacement per report.
        for _ in range(17):
            qmp_commands(self.qmp, [('input-send-event', {'events': [
                {'type': 'rel', 'data': {'axis': axis, 'value': -127}} for axis in ('x', 'y')]})])
            time.sleep(.015)
        qmp_commands(self.qmp, [('input-send-event', {'events': [
            {'type': 'rel', 'data': {'axis': 'x', 'value': 48}},
            {'type': 'rel', 'data': {'axis': 'y', 'value': 16}}]})])
        time.sleep(.04)
        for label, visible in (('minimize', False), ('activate', True)):
            start = time.monotonic()
            self.button('left')
            try:
                observed = self.expect(window, visible=visible)
            except RuntimeError as error:
                raise RuntimeError(f'Waybar task {label} failed') from error
            self.latency[label] = round((observed - start) * 1000, 2)
        self.button('middle')
        self.expect(window, visible=False)

    def measure_client(self):
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            width, height, pixels = self.frame()
            # PNG/PPM gives RGB, while the RFB observer compares its raw BGR bytes.
            at = pixels.find(bytes((64, 32, 128)) * 32)
            if at >= 0 and at % 3 == 0:
                self.measure(at // 3 % width + 15, at // 3 // width)
                self.keyboard.key('a')  # Let the client retire its test surfaces.
                return
        self.capture_path.write_bytes(f'P6\n{width} {height}\n255\n'.encode() + pixels)
        raise RuntimeError('latency client never painted its sample patch')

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
        window = (213, 64, 96)
        if self.stage == 5 and has_shell_prompt(observed):
            self.after = len(text)
            gpu = ' --gpu' if self.renderer == 'egl' else ''
            desktop = '' if self.panel == 'waybar' else ' --desktop'
            panel = ' --panel ' + self.panels['gtk'][0] if self.panel == 'gtk' else ''
            self.keyboard.type_text(
                f'TUNIX_DESKTOP_DEBUG=1 startwayland{desktop}{gpu}{panel}; echo desktop-exit:$?\n')
            self.stage += 1
        elif self.stage == 6 and 'Tunix native desktop ready' in observed:
            # The compositor publishes its socket before the TVVT PTY maps.
            self.expect((0, 0, 0))
            time.sleep(.35)
            if self.panel in self.panels:
                self.expect(self.panels[self.panel][1], panel=True, timeout=15)
            if self.panel == 'waybar':
                self.expect_clock()
            if self.apps:
                self.check_terminal_damage()
                self.check_htop()
            self.keyboard.type_text('/usr/bin/tvvt-desktop-probe --native-window &\n')
            self.expect(window)
            self.keyboard.key('ctrl-alt-f12')
            self.expect(window, visible=False)
            self.keyboard.key('ctrl-alt-f12')
            self.expect(window)
            if self.panel == 'waybar':
                self.check_waybar(window)
            if self.panel == 'gtk':
                self.keyboard.key('meta_l-esc')
                self.keyboard.type_text('/usr/bin/tvvt-gtk-probe --window &\n')
                self.expect((65, 109, 162), timeout=15)
                self.expect(self.panels['gtk'][1], panel=True)
            if self.renderer == 'egl':
                self.keyboard.key('meta_l-esc')
                self.keyboard.type_text('/usr/bin/glfw-interop --desktop &\n')
                self.expect((19, 149, 223), timeout=12)
                if self.panel in self.panels:
                    self.expect(self.panels[self.panel][1], visible=False, panel=True)
                qmp_commands(self.qmp, [('send-key', {'keys': [{'type': 'qcode', 'data': 'a'}],
                                                     'hold-time': 750})])
                self.expect((19, 149, 223), visible=False)
            if self.panel == 'waybar':
                # The task and any accelerated client have retired. The bar's
                # clock and the terminal cursor can still cause small updates.
                time.sleep(.25)
                before = self.serial.read_bytes().count(b'Native output present')
                time.sleep(1)
                self.idle_presents = self.serial.read_bytes().count(b'Native output present') - before
                if self.idle_presents > 8:
                    raise RuntimeError(f'native output presented {self.idle_presents} frames while idle')
                bar_pid = re.findall(rb'Desktop panel launched pid=(\d+)', self.serial.read_bytes())[-1]
                self.keyboard.type_text('kill -KILL ' + bar_pid.decode() + '\n')
                self.expect(self.panels[self.panel][1], visible=False, panel=True)
                self.expect(self.panels[self.panel][1], panel=True, timeout=15)
            self.keyboard.key('ctrl-alt-backspace')
            self.stage += 1
        elif self.stage == 7 and has_shell_prompt(observed):
            if 'desktop-exit:0' not in observed.splitlines():
                raise RuntimeError('native TVVT session failed: ' + observed)
            self.expect(window, visible=False)
            self.after = len(text)
            gpu = ' --gpu' if self.renderer == 'egl' else ''
            self.keyboard.type_text(
                f'TUNIX_DESKTOP_DEBUG=1 startwayland --desktop{gpu}; echo desktop-exit:$?\n')
            self.stage += 1
        elif self.stage == 8 and 'Tunix native desktop ready' in observed:
            pid = re.findall(r'Desktop compositor launched pid=(\d+)', observed)[-1]
            time.sleep(.35)
            self.keyboard.type_text('kill -KILL ' + pid + '\n')
            self.stage += 1
        elif self.stage == 9 and has_shell_prompt(observed):
            if 'desktop-exit:137' not in observed.splitlines():
                raise RuntimeError('native TVVT did not restore the console after a crash: ' + observed)
            self.expect(window, visible=False)
            self.after = len(text)
            if self.measure:
                self.keyboard.type_text(
                    'SHELL=/usr/bin/wayland-latency startwayland --desktop --gpu; echo latency-exit:$?\n')
                self.stage += 1
            else:
                self.done = True
        elif self.stage == 10 and 'Tunix native desktop ready' in observed:
            self.measure_client()
            # This session's only PTY job is the benchmark. Its clean exit
            # retires the terminal and returns control to the text shell.
            self.stage += 1
        elif self.stage == 11 and has_shell_prompt(observed):
            if 'latency-exit:0' not in observed.splitlines():
                raise RuntimeError('could not close the latency session: ' + observed)
            self.done = True

    def report(self):
        return dict(renderer=self.renderer, authenticated_user='tester', terminal_wayland_launch=True,
                    native_scanout=True, vt_roundtrip=True, text_restored=True,
                    accelerated_client=self.renderer == 'egl', panel=self.panel,
                    taskbar_observed_ms=self.latency, idle_presents_per_second=self.idle_presents,
                    htop_alt_screen_cycles=self.htop_cycles, compositor_crash_recovered=True)
