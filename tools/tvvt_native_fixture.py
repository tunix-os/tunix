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

    def __init__(self, qmp, serial, uefi, work, renderer, panel, measure, *, apps=False,
                 interactive_samples=0, workers=0, loads=(), w9_trace=False,
                 tuning=(), results=None, animation=0, key_latency=False, key_flush=False,
                 game=None, game_delay=False, geany=None, doom=None, profile_trace=False,
                 sync_present=False):
        super().__init__(qmp, serial, uefi)
        self.work = work
        self.renderer = renderer
        self.panel = panel
        self.measure = measure
        self.interactive_samples = interactive_samples
        self.workers = workers
        self.loads = loads
        self.w9_trace = w9_trace
        self.tuning = tuning
        self.results = results
        self.animation = animation
        self.key_latency = key_latency
        self.key_flush = key_flush
        self.game = game
        self.game_delay = game_delay
        self.geany = geany
        self.doom = doom
        self.profile_trace = profile_trace
        self.sync_present = sync_present
        self.damage_uploads = None
        self.replay_error = None
        self.apps = apps
        self.htop_cycles = 0
        self.capture_path = serial.with_suffix('.desktop-failed.ppm')
        self.latency = {}
        self.idle_presents = None
        self.appearance = False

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

    def expect(self, rgb, *, visible=True, panel=False, timeout=8, minimum=None, rows=None):
        deadline = time.monotonic() + timeout
        match = bytes(rgb)
        while time.monotonic() < deadline:
            width, height, pixels = self.frame()
            # Check a substantial solid area, or the top 50 rows for a panel.
            if rows:
                scope = pixels[rows[0] * width * 3:rows[1] * width * 3]
            else:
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

    def move_to(self, x, y):
        width, height, _ = self.frame()
        def move(dx, dy):
            events = [{'type': 'rel', 'data': {'axis': axis, 'value': value}}
                      for axis, value in (('x', dx), ('y', dy)) if value]
            qmp_commands(self.qmp, [('input-send-event', {'events': events})])
            time.sleep(.025)

        # Relative USB reports saturate at 127 pixels per axis.
        for _ in range((max(width, height) + 126) // 127):
            move(-127, -127)
        while x or y:
            dx, dy = min(x, 127), min(y, 127)
            move(dx, dy)
            x, y = x - dx, y - dy

    def choose_accent(self, rgb):
        self.keyboard.key('alt-c')
        swatch = bytes(rgb) * 12
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            width, height, pixels = self.frame()
            # The stock GTK palette contains this solid swatch. Click the
            # middle of a run of pixels so borders and hover states do not matter.
            at = pixels.find(swatch, width * 100 * 3)
            if at >= 0 and at % 3 == 0:
                self.move_to(at // 3 % width + 6, at // 3 // width + 5)
                self.button('left')
                self.button('left')
                return
            time.sleep(.03)
        self.capture_path.write_bytes(f'P6\n{width} {height}\n255\n'.encode() + pixels)
        raise RuntimeError('GTK accent picker did not show its color swatch')

    def check_appearance(self):
        background = (241, 244, 248)
        midnight = (36, 32, 55)
        default = self.panels['waybar'][1]
        accent = (192, 97, 203)
        # Paint an explicit RGB background, then use the installed clear command
        # so those cells do not obscure the later default-color change.
        self.keyboard.type_text(
            'appearance_shell=alive; /usr/bin/tvvt-desktop-probe --terminal-size > ~/.appearance-before; '
            "mkdir -p ~/.config/tvvt ~/.config/tunix-desktop; "
            "printf 'background=#3e204c\\nforeground=#e0e1ff\\n' > ~/.config/tvvt/config; "
            "printf '\\033[48;2;48;81;113m\\033[2J\\033[H\\033[0m'\n")
        self.expect((48, 81, 113))
        self.keyboard.type_text("clear; printf '\\0337\\033[14;5H\\033[1;31;7m      \\033[0m\\0338'\n")
        self.expect((48, 81, 113), visible=False)
        self.expect((255, 85, 85), minimum=128)
        before = self.serial.read_bytes().count(b'Desktop panel launched pid=')
        self.move_to(51, 16)
        self.button('left')
        self.expect(background, timeout=15)
        self.expect((16, 25, 34), minimum=1000, rows=(100, 400))
        self.choose_accent(accent)
        self.keyboard.key('alt-f')
        self.keyboard.key('down')
        self.keyboard.key('alt-w')
        self.keyboard.key('down')
        self.keyboard.key('alt-a')
        self.expect(midnight, panel=True)
        self.expect(accent, minimum=128, panel=True)
        self.expect((35, 41, 65), minimum=1000, rows=(100, 400))
        self.expect(accent, minimum=128, rows=(800, 1030))
        self.keyboard.key('alt-w')
        self.keyboard.key('up')
        self.keyboard.key('alt-p')
        self.keyboard.key('down')
        self.keyboard.key('down')
        self.keyboard.key('ctrl-pgdn')
        self.keyboard.key('alt-s')
        self.keyboard.key('ctrl-a')
        self.keyboard.type_text('16')
        self.keyboard.key('alt-b')
        self.keyboard.key('alt-i')
        self.keyboard.key('alt-g')
        self.keyboard.key('down')
        self.keyboard.key('alt-r')
        self.keyboard.key('ctrl-a')
        self.keyboard.type_text('2')
        self.keyboard.key('alt-a')
        self.expect(default, panel=True)
        self.keyboard.key('ctrl-w')
        self.expect(background, visible=False)
        self.expect((62, 32, 76))
        self.expect((224, 225, 255), minimum=24)
        self.expect((170, 0, 0), minimum=128)
        self.expect((255, 85, 85), visible=False, minimum=128)
        if self.serial.read_bytes().count(b'Desktop panel launched pid=') != before:
            raise RuntimeError('Waybar restarted during an appearance change')
        self.keyboard.type_text(
            'echo "$appearance_shell" > ~/.appearance-shell; /usr/bin/tvvt-desktop-probe --terminal-size > ~/.appearance-after\n')
        self.appearance = True

    def check_waybar(self, window):
        # The taskbar follows the Appearance launcher.
        self.move_to(152, 16)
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

    def measure_client(self, case='latency', samples=1000, retire='a'):
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            width, height, pixels = self.frame()
            # PNG/PPM gives RGB, while the RFB observer compares its raw BGR bytes.
            at = pixels.find(bytes((64, 32, 128)) * 32)
            if at >= 0 and at % 3 == 0:
                self.measure(at // 3 % width + 15, at // 3 // width, case=case, samples=samples)
                self.keyboard.key(retire)  # Let the client retire its test surfaces.
                return
        self.capture_path.write_bytes(f'P6\n{width} {height}\n255\n'.encode() + pixels)
        raise RuntimeError('latency client never painted its sample patch')

    def measure_desktop(self):
        self.expect(self.panels['waybar'][1], panel=True, timeout=15)
        if self.doom:
            from doom_replay import replay
            replay(self)
            return
        if self.geany:
            from geany_replay import replay
            self.measure('measurement_start')
            replay(self)
            self.measure('measurement_end')
            return
        if self.game is not None:
            self.keyboard.type_text(
                '/usr/bin/glfw-interop --redraw >> "$LATENCY_REPORT" & redraw=$!; sleep 1; '
                f'/usr/bin/glfw-interop --game {self.game} {self.interactive_samples + 64}; '
                'game=$?; kill -TERM "$redraw"; wait "$redraw" && [ "$game" -eq 0 ] && '
                'printf "\\033[48;2;22;77;144m            \\033[0m\\n"\n')
            self.measure_client('game', self.interactive_samples, retire='q')
            self.expect((22, 77, 144), minimum=128)
            return
        for workload in (('keys',) if self.key_latency else ('gui', 'terminal')):
            for load in self.loads or ('idle', 'loaded'):
                workers = self.workers if load in ('cpu', 'loaded') else int(load in ('io', 'gpu'))
                case = f'{workload}-{load}'
                kind = ' ' + load if self.loads else ''
                command = f'/usr/bin/wayland-latency {workload} {self.interactive_samples} {workers}{kind}'
                if load == 'glmark':
                    command = (
                        'glmark2-es2-wayland --size 640x480 -b build:duration=1 --reuse-context '
                        '--run-forever > "$HOME/.glmark" 2>&1 & glmark=$!; sleep 3; '
                        'before=$(grep -c " Frames:" "$HOME/.glmark"); '
                        f'{command}; code=$?; after=$(grep -c " Frames:" "$HOME/.glmark"); '
                        'kill -TERM "$glmark"; wait "$glmark"; '
                        'echo "GLMARK_WINDOW $before $after" >> "$LATENCY_REPORT"; '
                        'cat "$HOME/.glmark" >> "$LATENCY_REPORT"; [ "$code" -eq 0 ]')
                self.keyboard.type_text(command + ' && printf "\\033[48;2;22;77;144m            \\033[0m\\n"\n')
                if self.key_latency:
                    self.expect((64, 32, 128), minimum=512, timeout=15)
                    self.measure(case, self.interactive_samples)
                else:
                    self.measure_client(case, self.interactive_samples)
                # The shell paints this marker only after normal client exit
                # and collection of all CPU workers.
                self.expect((22, 77, 144), minimum=128)
                self.keyboard.type_text("printf '\\033[2J\\033[H'\n")
                self.expect((22, 77, 144), visible=False, minimum=128)
                print(f'PASS: {case} desktop latency ({self.interactive_samples} samples)', flush=True)
        if self.animation:
            for shape in ('window', 'fullscreen'):
                self.keyboard.type_text(
                    f'/usr/bin/glfw-interop --animate {shape} {self.animation} >> "$LATENCY_REPORT"'
                    ' && printf "\\033[48;2;22;77;144m            \\033[0m\\n"\n')
                self.expect((22, 77, 144), minimum=128, timeout=30)
                self.keyboard.type_text("printf '\\033[2J\\033[H'\n")
                self.expect((22, 77, 144), visible=False, minimum=128)

    def tick(self, text):
        if self.done:
            return
        if self.loads and (not self.geany or self.tuning) and self.stage < 5:
            # W9 uses a disposable demo account so runtime tuning can run
            # before the session under the usual machine-admin authority.
            if self.stage == 0:
                self.advance(text, ' login: ', 'root')
            elif self.advance(text, 'Password: ', '') or has_shell_prompt(text[self.after:]):
                self.stage = 5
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
        if self.interactive_samples:
            self.tick_interactive(text, observed)
            return
        sync = 'TUNIX_SYNC_PRESENT=1 ' if self.sync_present else ''
        if self.stage == 5 and has_shell_prompt(observed):
            self.after = len(text)
            gpu = ' --gpu' if self.renderer == 'egl' else ''
            desktop = '' if self.panel == 'waybar' else ' --desktop'
            panel = ' --panel ' + self.panels['gtk'][0] if self.panel == 'gtk' else ''
            self.keyboard.type_text(
                f'{sync}TUNIX_DESKTOP_DEBUG=1 startwayland{desktop}{gpu}{panel}; echo desktop-exit:$?\n')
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
            if self.panel == 'waybar':
                self.check_appearance()
            self.keyboard.type_text('/usr/bin/tvvt-desktop-probe --native-window &\n')
            self.expect(window)
            if self.appearance:
                self.expect((220, 233, 251), minimum=1800)
                self.expect((192, 97, 203), minimum=700, rows=(150, 750))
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
                ('cat ~/.config/tunix-desktop/appearance.conf; '
                 'echo appearance-shell:$(cat ~/.appearance-shell); '
                 'echo appearance-grid:$(cat ~/.appearance-before):$(cat ~/.appearance-after); '
                 if self.appearance else '') +
                f'{sync}TUNIX_DESKTOP_DEBUG=1 startwayland --desktop{gpu}; echo desktop-exit:$?\n')
            self.stage += 1
        elif self.stage == 8 and 'Tunix native desktop ready' in observed:
            if self.appearance:
                grid = re.search(r'^appearance-grid:(\d+ \d+):(\d+ \d+)$', observed, re.MULTILINE)
                for value in ('waybar=default', 'decorations=light', 'frame_style=vector', 'accent=#c061cb',
                              'terminal.antialias=mono', 'terminal.pixels=16', 'terminal.bold=0', 'terminal.bold_bright=0',
                              'terminal.history_bytes=2097152', 'terminal.background=#3e204c',
                              'terminal.foreground=#e0e1ff', 'appearance-shell:alive'):
                    if value not in observed.splitlines():
                        raise RuntimeError(f'Appearance did not save {value}: {observed}')
                if not grid or grid[1] == grid[2]:
                    raise RuntimeError(f'TVVT did not resize its running PTY: {observed}')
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
                    f'{sync}SHELL=/usr/bin/wayland-latency startwayland --desktop --gpu; echo latency-exit:$?\n')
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

    def tick_interactive(self, text, observed):
        if self.stage == 5 and has_shell_prompt(observed):
            self.after = len(text)
            gpu = ' --gpu' if self.renderer == 'egl' else ''
            sync = 'TUNIX_SYNC_PRESENT=1 ' if self.sync_present else ''
            command = f'{sync}TUNIX_DESKTOP_PROFILE=1 startwayland{gpu}; echo benchmark-desktop:$?'
            if self.loads:
                settings = ''.join(f'sysctl {variable} && ' for variable in self.tuning)
                trace = (f'TUNIX_W9_TRACE={len(self.loads) * (self.interactive_samples + 64)} '
                         'LATENCY_GUEST_TRACE=1 ' if self.w9_trace else '')
                if self.profile_trace:
                    trace = f'TUNIX_KEY_TRACE={len(self.loads) * (self.interactive_samples + 64)} '
                if self.game is not None:
                    trace = f'TUNIX_KEY_TRACE={self.interactive_samples + 65} '
                    if self.game_delay:
                        trace += 'TUNIX_P0_FRAME_DELAY=1 '
                if self.key_latency and self.w9_trace:
                    trace = f'TUNIX_KEY_TRACE={len(self.loads) * (self.interactive_samples + 64)} '
                    if self.key_flush:
                        trace += 'TUNIX_KEY_FLUSH=1 '
                command = (f'{settings}LATENCY_REPORT=$HOME/.w9-report {trace}{sync}'
                           f'TUNIX_DESKTOP_PROFILE=1 startwayland{gpu}; '
                           's=$?; cat "$HOME/.w9-report" 2>/dev/null; echo benchmark-desktop:$s')
            self.keyboard.type_text(command + '\n')
            self.stage += 1
        elif self.stage == 6 and 'Tunix native desktop ready' in observed:
            for variable in self.tuning:
                if variable.replace('=', ' = ') not in observed.splitlines():
                    raise RuntimeError(f'startup did not confirm {variable}')
            if self.doom or self.geany:
                try:
                    self.measure_desktop()
                except (RuntimeError, OSError) as error:
                    # End the graphical session so the shell can print the
                    # application's redirected diagnostic output on COM1.
                    self.replay_error = error
            else:
                self.measure_desktop()
            self.keyboard.key('ctrl-alt-backspace')
            self.stage += 1
        elif self.stage == 6 and re.search(r'^benchmark-desktop:[1-9]\d*$', observed, re.MULTILINE):
            raise RuntimeError('interactive desktop failed to start: ' + observed)
        elif self.stage == 7 and has_shell_prompt(observed):
            if 'benchmark-desktop:0' not in observed.splitlines():
                raise RuntimeError('interactive desktop did not close cleanly: ' + observed)
            damage = re.search(r'Desktop SHM damage: uploads=(\d+) copied=(\d+) whole=(\d+)', observed)
            if damage:
                self.damage_uploads = dict(zip(('uploads', 'copied_bytes', 'whole_buffer_bytes'),
                                               map(int, damage.groups()), strict=True))
            if self.replay_error:
                raise RuntimeError(observed) from self.replay_error
            if self.doom:
                from doom_replay import collect
                collect(observed, self)
            elif self.geany:
                from geany_replay import collect
                collect(observed, self.results, self.geany)
            elif self.game is not None:
                from desktop_game_latency import collect
                collect(observed, self.results, self.game, self.interactive_samples, self.game_delay)
            elif self.key_latency:
                from wayland_key_latency import collect_tunix
                collect_tunix(observed, self.results, self.loads, self.workers, self.w9_trace)
                if 'glmark' in self.loads:
                    from glmark_report import collect_glmark
                    collect_glmark(observed, self.results)
            elif self.loads:
                from wayland_w9 import collect
                collect(observed, self.results, self.loads, self.interactive_samples,
                        self.workers, self.w9_trace, self.animation)
            self.done = True

    def report(self):
        if self.interactive_samples:
            return dict(renderer=self.renderer, panel=self.panel, samples_per_case=self.interactive_samples,
                        loaded_workers=self.workers, loads=self.loads, tuning=self.tuning,
                        synchronous_present=self.sync_present, damage_uploads=self.damage_uploads,
                        text_restored=True)
        return dict(renderer=self.renderer, authenticated_user='tester', terminal_wayland_launch=True,
                    native_scanout=True, vt_roundtrip=True, text_restored=True,
                    synchronous_present=self.sync_present,
                    accelerated_client=self.renderer == 'egl', panel=self.panel,
                    taskbar_observed_ms=self.latency, idle_presents_per_second=self.idle_presents,
                    htop_alt_screen_cycles=self.htop_cycles, compositor_crash_recovered=True,
                    appearance_live_panel=self.appearance)
