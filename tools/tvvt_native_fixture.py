# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Qualify the direct wlroots desktop from an authenticated foreground VT."""
import json
import re
import subprocess
import time

from iommu_test import qmp_commands
from terminal_fixture import has_shell_prompt
from wayland_login_fixture import GraphicalLoginFixture


class NativeDesktopFixture(GraphicalLoginFixture):
    panels = {'gtk': ('/usr/bin/tvvt-gtk-probe', (56, 160, 122)),
              'waybar': ('/usr/bin/waybar', (31, 38, 48)),
              'quickshell': ('/usr/bin/tvvt-shell', (19, 22, 34))}

    def __init__(self, qmp, serial, uefi, work, renderer, panel, measure, *, apps=False, bus=False, panel_profile=None,
                 interactive_samples=0, workers=0, loads=(), w9_trace=False, scale=100, scanout=None,
                 tuning=(), results=None, animation=0, key_latency=False, key_flush=False,
                 game=None, game_delay=False, geany=None, doom=None, profile_trace=False,
                 sync_present=False, force_compose=False, extended=False, guard=False, capture=False, hotplug=False,
                 suite=None, expected_renderer=None):
        super().__init__(qmp, serial, uefi)
        self.settings_demo = suite == 'settings-demo'
        self.suite = 'settings' if self.settings_demo else suite
        self.work = work
        self.renderer = renderer
        self.expected_renderer = expected_renderer
        self.guard = guard
        self.capture = capture
        self.failures = []
        self.shell_verified = False
        self.panel = panel
        self.panel_profile = panel_profile
        self.panel_idle = None
        # The paired keyboard benchmark always gets its own demo root. Keep
        # large traces off the VT. At thousands of events, replaying them on
        # the console takes longer than the workload and can mask clean exits.
        self.key_files = ('/var/.w9-keys', '/var/.w9-compositor') if (
            panel_profile and key_latency) else None
        self.measure = measure
        self.interactive_samples = interactive_samples
        self.scale = scale
        self.scanout = scanout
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
        self.extended = extended
        self.hotplug = hotplug
        self.lock_style = 'night' if renderer == 'pixman' else 'light'
        self.withdrawn = set()
        self.placeholder = None
        self.sync_present = sync_present
        self.force_compose = force_compose
        self.damage_uploads = None
        self.frame_stats = {}
        self.delay_followers = extended and not sync_present
        self.replay_error = None
        self.apps = apps
        self.bus = bus
        self.bus_timings = {}
        self.htop_cycles = 0
        self.capture_path = serial.with_suffix('.desktop-failed.ppm')
        self.latency = {}
        self.idle_presents = None
        self.static_presents = None
        self.appearance = False

    def check_static_session(self):
        # No clients, blink timers or clock updates. Even the output with a
        # delayed sibling should stop submitting once the first repaint lands.
        deadline = time.monotonic() + 5
        while time.monotonic() < deadline:
            width, height, pixels = self.frame()
            shade = pixels[:3]
            if shade != bytes(3) and pixels.count(shade) > width * height * .98:
                break
            time.sleep(.05)
        else:
            raise RuntimeError('missing static desktop background')
        time.sleep(.35)
        marker = b'Native output present'
        before = self.serial.read_bytes().count(marker)
        time.sleep(1)
        self.static_presents = self.serial.read_bytes().count(marker) - before
        if self.static_presents:
            raise RuntimeError(f'unrequested repaint on quiescent desktop: {self.static_presents}')

        # Both optional components are absent. The launcher must be able
        # to create an independent application with a working, focused PTY.
        self.keyboard.key('meta_l-spc')
        time.sleep(.2)
        self.keyboard.type_text('tvvtt --window\n')
        self.expect((62, 32, 76) if self.appearance else (0, 0, 0), minimum=20000)

    def collect_frames(self, observed):
        for name, values in re.findall(r'^WCFRAME (\S+) (.+)$', observed, re.MULTILINE):
            self.frame_stats[name] = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', values)}
        outputs = list(self.frame_stats.values())
        expected = 3 if self.hotplug else 2 if self.extended else 1
        if len(outputs) != expected or not all(h.get('frames') for h in outputs):
            raise RuntimeError(f'missing per-output statistics: {self.frame_stats}')
        if not any(h['partial'] and h['damaged'] < h['area'] for h in outputs):
            raise RuntimeError(f'every frame reported full damage: {self.frame_stats}')
        direct = sum(h["direct"] for h in outputs)
        if (self.force_compose or self.renderer == 'pixman') and direct:
            raise RuntimeError(f'unexpected direct scanout: {self.frame_stats}')
        if self.renderer == 'egl' and not self.force_compose:
            # A fractional logical size can round back to one pixel
            # less than the physical mode. Only a full scanout-sized
            # buffer is eligible for direct presentation.
            exact = not self.scanout or all(
                (pixels * 100 // self.scale * self.scale + 50) // 100 == pixels
                for pixels in self.scanout)
            if self.animation and exact and direct < self.animation // 2:
                raise RuntimeError(f'no sustained fullscreen scanout: {self.frame_stats}')
            if not self.interactive_samples and not self.suite and not direct:
                raise RuntimeError(f'fullscreen snapshot never reached scanout: {self.frame_stats}')
        if self.delay_followers and not self.interactive_samples:
            if not any(h['delayed'] and h['peer_frames'] > 0 for h in outputs):
                raise RuntimeError(f'primary made no progress during slow present: {self.frame_stats}')

    @staticmethod
    def inactive_glyphs(width, pixels):
        # qemu/ui/console.c draws a gray "Display output is not active."
        # in the host frontend. Compare the actual glyphs across mode sizes.
        if not pixels or pixels.translate(None, b'\0\xaa'):
            return None
        row = width * 3
        mask = [pixels[i:i+row].strip(b'\0') for i in range(0, len(pixels), row)]
        return tuple(line for line in mask if line)

    def expect_protected(self, denied=False, prompt_head=0):
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            if self.hotplug and not self.capture:
                text = bytes.fromhex('132538' if self.lock_style == 'light' else 'ffffff')
                present = True
                for head in range(3):
                    width, height, pixels = self.frame(secondary=head)
                    if head != prompt_head:
                        present &= not any(pixels) or (head in self.withdrawn and bool(self.placeholder) and
                                                       self.inactive_glyphs(width, pixels) == self.placeholder)
                        continue
                    # The shell can choose the trusted night panel and accent.
                    # No desktop pixels may be visible outside the panel.
                    y = height // 2
                    label = pixels[3 * width * (y - 16):3 * width * y]
                    notice = pixels[3 * width * y:3 * width * (y + 16)]
                    present &= (pixels.count(bytes.fromhex('c061cb')) > 128 and
                                not any(pixels[:3 * width * (y - 32)]) and
                                not any(pixels[3 * width * (y + 32):]) and
                                label.count(text) > 80 and
                                (not denied or notice.count(text) > 80))
                if present:
                    return
                time.sleep(.05)
                continue
            width, _, pixels = self.frame()
            label, notice = pixels[:48*width], pixels[48*width:96*width]
            if (label.count(b'\xff'*3) > 80 and not any(pixels[96*width:])
                    and (not denied or notice.count(b'\xff'*3) > 80)):
                if self.extended and any(self.frame(secondary=True)[2]):
                    raise RuntimeError('uncovered secondary display during lock')
                return
            time.sleep(.05)
        if self.hotplug:
            for head in range(3):
                w, h, pixels = self.frame(secondary=head)
                self.serial.with_suffix(f'.guard-{head}.ppm').write_bytes(f'P6\n{w} {h}\n255\n'.encode() + pixels)
        raise RuntimeError(f'trusted unlock prompt was not presented on the covered seat {prompt_head=} {denied=}')

    def await_resume(self, earlier):
        # The seat stays paused while even one output still has its first
        # frame in flight. A visible primary alone is insufficient.
        deadline = time.monotonic() + 6
        while time.monotonic() < deadline:
            if self.serial.read_bytes().count(b'All native outputs ready') > earlier:
                return
            time.sleep(.03)
        raise RuntimeError('the resumed seat did not finish preparing all outputs')

    def check_lock(self, window):
        earlier = self.serial.read_bytes().count(b'All native outputs ready')
        if self.panel == 'quickshell' and not self.capture:
            self.move_to(self.frame()[0] - 72, 20)
            self.button('left')
        else:
            self.keyboard.key('meta_l-l')
        self.expect_protected()
        if self.hotplug:
            self.keyboard.type_text('partial')
            self.change_viewer(0, 0, 0, None)
            self.expect_protected(prompt_head=1)
            self.change_viewer(1, 0, 0, None)
            self.expect_protected(prompt_head=None)
            self.keyboard.type_text(self.password + '\n')
            time.sleep(.3)
            self.change_viewer(1, 1280, 800, None)
            self.expect_protected(prompt_head=1)
            self.change_viewer(0, 1920, 1080, None)
            self.expect_protected()
            # Return a different set of active outputs to the desktop.
            # The greeter covers the new arrival before accepting secrets.
            self.change_viewer(2, 960, 720, None)
            self.expect_protected()
            self.change_viewer(1, 0, 0, None)
            self.expect_protected()
        self.keyboard.key('ctrl-alt-f12')
        self.keyboard.type_text('incorrect\n')
        self.expect_protected(denied=True)
        self.keyboard.type_text(self.password + '\n')
        self.expect(window)
        self.await_resume(earlier)
        if self.hotplug:
            width, height, pixels = self.frame(secondary=2)
            if (width, height) != (960, 720) or not any(pixels):
                raise RuntimeError('the resumed desktop did not adopt the new display')
            self.change_viewer(1, 1280, 800, rb'Monitor .* logical=1280x800')
            self.change_viewer(2, 0, 0, rb'Disconnected TUNIX-')
            self.check_extension()
        if self.password in self.serial.read_text(errors='replace'):
            raise RuntimeError('unlock password reached the serial console')

    def check_extension(self):
        expected = ('logical=1920x1080 origin=0,0', 'logical=1280x800 origin=1920,0')
        logs = self.serial.read_text(errors='replace')
        if not all(entry in logs for entry in expected):
            raise RuntimeError('missing secondary output or incorrect extended layout')
        # The QMP console selector works independently of the active head.
        for _ in range(100):
            width, height, pixels = self.frame(secondary=True)
            bg = bytes.fromhex('3e204c') if self.appearance else bytes(3)
            body = pixels[1280 * 3 * 36:]
            if (width, height) == (1280, 800) and body.count(bg) > 50000 and body != bg * (len(body) // 3):
                return
            time.sleep(.05)
        self.capture_path.write_bytes(f'P6\n{width} {height}\n255\n'.encode() + pixels)
        raise RuntimeError('secondary output did not present its own terminal')

    def check_terminal_focus(self):
        # Click across the seam in each direction. With one PTY per output,
        # only the activated terminal can print the matching color patch.
        width, _, _ = self.frame()
        for head, color in ((1, (91, 57, 225)), (0, (121, 27, 154))):
            self.move_to(width * head + 400, 320)
            self.button('left')
            shade = ';'.join(map(str, color))
            self.keyboard.type_text(f"printf '\\033[48;2;{shade}m            \\033[0m\\n'\n")
            until = time.monotonic() + 5
            while self.frame(secondary=head)[2].count(bytes(color)) < 128:
                if time.monotonic() >= until:
                    raise RuntimeError(f'failed to focus the terminal on head {head}')
                time.sleep(.025)
            if self.frame(secondary=1 - head)[2].count(bytes(color)) >= 128:
                raise RuntimeError('mirrored output or shared terminal input')

    def change_viewer(self, head, width, height, expected):
        # RFB SetDesktopSize changes QEMU's UI info for this connector. It
        # goes through the actual device config IRQ, not a compositor hook.
        import socket
        from wayland_latency import Rfb

        if width:
            self.withdrawn.discard(head)
        else:
            self.withdrawn.add(head)
        start = self.serial.stat().st_size
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
            sock.settimeout(5)
            sock.connect(str(self.work / ('graphics.sock', 'side.sock', 'late.sock')[head]))
            peer = Rfb(sock)
            peer.send("BBHHBB", 251, 0, width, height, 0, 0)
            # Require QEMU's ExtendedDesktopSize reply before closing.
            # A socket close can race delivery of the framebuffer request.
            if peer.receive(8) != bytes.fromhex("0000000100010004"):
                raise RuntimeError(f'viewer did not forward {width}x{height} head={head}')
            peer.receive(28)
            if expected is None:
                return
            for _ in range(150):
                if re.search(expected, self.serial.read_bytes()[start:]):
                    break
                time.sleep(.05)
            else:
                raise RuntimeError(f'viewer did not apply {width}x{height} head={head}')
        if width:
            for _ in range(100):
                w, h, pixels = self.frame(secondary=head)
                if (width, height) == (w, h) and any(pixels):
                    return
                time.sleep(.05)
            raise RuntimeError(f'no visible {width}x{height} frame after topology change')

    def check_hotplug(self, window):
        # The probe fits on the smaller display, but keeping its old origin
        # would clip both its right edge and its bottom. Count the actual
        # client pixels on both moves, allowing for a pointer over the window.
        color = bytes(window)
        width, height, _ = self.frame()
        self.expect(window, minimum=width * height // 3)
        original = self.frame()[2].count(color)
        for head, direction in ((1, 'right'), (0, 'left')):
            self.keyboard.key('meta_l-shift-' + direction)
            until = time.monotonic() + 6
            while self.frame(secondary=head)[2].count(color) < original * .99:
                if time.monotonic() >= until:
                    raise RuntimeError(f'floating window clipped on head {head}')
                time.sleep(.03)
            if head:
                self.expect(window, visible=False)

        # Advertised at boot but never enabled. This needs a new lease,
        # frame clock and terminal, with no resize or restart on either peer.
        self.change_viewer(2, 800, 600, rb'Monitor .* logical=800x600')
        if self.panel == 'quickshell':
            self.expect(self.panels[self.panel][1], panel=True, secondary=2)
            # Retire the new output with a previously used launcher open.
            # Its old selection must not migrate to an unrelated monitor.
            third_x = self.frame()[0] + self.frame(secondary=1)[0]
            self.move_to(third_x + 21, 20)
            for attempt in range(2):
                self.button('left')
                self.expect((19, 22, 34), minimum=16000, rows=(55, 540), secondary=2)
                if not attempt:
                    self.keyboard.key('esc')
                    self.expect((19, 22, 34), minimum=16000, rows=(55, 540), secondary=2,
                                visible=False)
            self.keyboard.type_text('>unexpected')
        before = self.serial.read_bytes()
        if before.count(b'Big Terminal launched') != 3:
            raise RuntimeError('missing independent terminal on the new connector')
        self.change_viewer(2, 0, 0, rb'Disconnected TUNIX-')
        for _ in range(20):
            width, _, pixels = self.frame(secondary=2)
            self.placeholder = self.inactive_glyphs(width, pixels)
            if self.placeholder or not any(pixels):
                break
            time.sleep(.05)
        else:
            raise RuntimeError('disconnected connector retained guest pixels')
        # A non-zero update establishes UI state even on a previously
        # unconfigured viewer. Remove the primary, then the final monitor.
        self.change_viewer(1, 1024, 768, rb'Resized .* to 1024x768')
        self.change_viewer(0, 1440, 900, rb'Resized .* to 1440x900')
        self.change_viewer(0, 0, 0, rb'Disconnected TUNIX-')
        self.change_viewer(1, 0, 0, rb'Disconnected TUNIX-')
        self.change_viewer(0, 1920, 1080, rb'Monitor .* logical=1920x1080')
        self.change_viewer(1, 1280, 800, rb'Monitor .* logical=1280x800')
        self.check_extension()
        if self.panel == 'quickshell':
            for head in (0, 1):
                self.expect(self.panels[self.panel][1], panel=True, secondary=head)
            if self.serial.read_bytes().count(b'Desktop panel launched') != 1:
                raise RuntimeError('hotplug restarted the panel')
            self.move_to(24, 20)
            self.button('left')
            self.expect((19, 22, 34), minimum=16000, rows=(55, 700))
            self.keyboard.key('esc')
            self.expect((19, 22, 34), minimum=16000, rows=(55, 700), visible=False)
        after = self.serial.read_bytes()[len(before):]
        if b'Desktop compositor launched' in after or b'Big Terminal launched' in after:
            raise RuntimeError('monitor swap replaced the session or an existing terminal')
        self.expect(window)

    def frame(self, secondary=False):
        if self.renderer == 'egl':
            capture = self.work / 'desktop-native.png'
            subprocess.run(['vncdo', '-t', '5', '--nocursor', '-s',
                            str(self.work / ('graphics.sock', 'side.sock', 'late.sock')[secondary]), 'capture', str(capture)],
                           check=True, stdout=subprocess.DEVNULL)
            ppm = subprocess.check_output(['convert', str(capture), '-depth', '8', 'ppm:-'])
        else:
            capture = self.work / 'desktop-native.ppm'
            options = {'filename': str(capture)}
            if secondary:
                options.update(device='testdisplay', head=int(secondary))
            qmp_commands(self.qmp, [('screendump', options)])
            ppm = capture.read_bytes()
        _, size, _, pixels = ppm.split(b'\n', 3)
        width, height = map(int, size.split())
        return width, height, pixels

    def expect(self, rgb, *, visible=True, panel=False, timeout=8, minimum=None, rows=None, secondary=0):
        deadline = time.monotonic() + timeout
        match = bytes(rgb)
        while time.monotonic() < deadline:
            width, height, pixels = self.frame(secondary=secondary)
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
        if self.extended:
            # The pointer may be on either monitor of this horizontal fixture.
            side_width, side_height, _ = self.frame(secondary=True)
            width += side_width
            height = max(height, side_height)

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

    def check_appearance(self):
        background = (19, 22, 34) if self.panel == "quickshell" else (16, 25, 30)
        midnight = (36, 32, 55)
        default = self.panels[self.panel][1]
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
        if self.panel == 'quickshell':
            width, _ = self.open_dashboard()
            self.move_to(width - 264, 192)
        else:
            self.move_to(51, 16)
        self.button('left')
        # Sample the navigation pane and form together. The dashboard
        # sits at the right edge and cannot satisfy this central region.
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            width, height, data = self.frame()
            center = width // 2
            if sum(data[3 * (y * width + center - 350):3 * (y * width + center + 120)].count(
                    bytes(background)) for y in range(height // 2, height // 2 + 100)) > 9500:
                break
            time.sleep(.05)
        else:
            raise RuntimeError("TVVT Settings did not open")
        time.sleep(.25)
        # Exercise real Qt key recording in both scopes. A desktop edit
        # also has to pass the compositor's own --check-config validation.
        # Navigate from Appearance to Shortcuts without wrapping through
        # unrelated system settings added at the end of the sidebar.
        for chord in ('alt-i', 'down', 'alt-o', 'down', 'ctrl-pgdn', 'ctrl-pgdn', 'ctrl-pgdn'):
            self.keyboard.key(chord)
            time.sleep(.12)
        for query, binding in (('page up', 'ctrl-shift-u'), ('files', 'ctrl-alt-y')):
            self.keyboard.key('ctrl-f')
            self.keyboard.type_text(query)
            for chord in ('alt-c', binding, 'ret'):
                self.keyboard.key(chord)
                time.sleep(.23)
        self.keyboard.key('ctrl-pgdn')
        time.sleep(.16)
        # The Sharing page opens the compositor's protected review prompt.
        # Its accent rule must cover three quarters of the output even when
        # there are no shares. Escape restores keyboard focus to Settings.
        self.keyboard.key('alt-v')
        self.expect((104, 220, 236), minimum=3200, rows=(240, 260))
        self.keyboard.key('esc')
        self.expect((104, 220, 236), visible=False, minimum=3200, rows=(240, 260))
        for _ in range(4):  # Sharing back to Appearance
            self.keyboard.key('ctrl-pgup')
        if self.panel == 'quickshell':
            # Switch only shell settings. The compositor accent stays unchanged.
            self.keyboard.key('alt-h')
            self.keyboard.key('home')
            self.keyboard.key('alt-k')
            self.keyboard.key('down')
            self.keyboard.key('alt-a')
            self.expect((16, 25, 30), panel=True)
            self.keyboard.key('alt-h')
            self.keyboard.key('down')
        self.keyboard.key('alt-k')
        self.keyboard.key('home' if self.hotplug else 'end')
        if self.hotplug and self.lock_style == 'light':
            self.keyboard.key('down')
        self.keyboard.key('alt-c')
        self.keyboard.key('ctrl-a')
        self.keyboard.type_text('#c061cb')
        # Exercise the software renderer with both optional effects disabled.
        if self.extended and self.renderer == 'pixman':
            self.keyboard.key('alt-d')
            self.keyboard.key('alt-m')
        self.keyboard.key('alt-f')
        self.keyboard.key('down')
        self.keyboard.key('alt-w')
        self.keyboard.key('down')
        # Choose "No panel" at the next login. The live panel must continue
        # to receive appearance updates and survive the restart test below.
        self.keyboard.key('alt-l')
        self.keyboard.key('end')
        self.keyboard.key('alt-a')
        self.expect(midnight if self.panel == 'waybar' else default, panel=True)
        self.expect(accent, minimum=128, panel=True)
        self.expect(background, rows=(150, 750), minimum=12000)
        self.expect(accent, minimum=128, rows=(120, 980))
        self.keyboard.key('alt-w')
        self.keyboard.key('up')
        self.keyboard.key('alt-p')
        self.keyboard.key('down')
        self.keyboard.key('down')
        self.keyboard.key('ctrl-pgdn')
        self.keyboard.key('alt-s')
        self.keyboard.key('ctrl-a')
        self.keyboard.type_text('13')
        self.keyboard.key('alt-b')
        self.keyboard.key('alt-i')
        self.keyboard.key('alt-g')
        self.keyboard.key('up')
        self.keyboard.key('alt-r')
        self.keyboard.key('ctrl-a')
        self.keyboard.type_text('2')
        self.keyboard.key('alt-a')
        self.expect(default, panel=True)
        # The switch hides the desktop terminal without closing its PTY.
        self.expect((62, 32, 76))
        self.keyboard.key('alt-t')
        time.sleep(.18)  # Qt activates checkboxes after the mnemonic animation.
        self.keyboard.key('alt-a')
        self.expect((62, 32, 76), visible=False)
        self.keyboard.key('alt-t')
        time.sleep(.18)  # Qt activates checkboxes after the mnemonic animation.
        self.keyboard.key('alt-a')
        self.expect((62, 32, 76))
        self.keyboard.key('ctrl-w')
        self.expect(background, visible=False, rows=(150, 750), minimum=12000)
        self.expect((62, 32, 76))
        self.expect((224, 225, 255), minimum=24)
        self.expect((170, 0, 0), minimum=128)
        self.expect((255, 85, 85), visible=False, minimum=128)
        if self.serial.read_bytes().count(b'Desktop panel launched pid=') != before:
            raise RuntimeError('Panel restarted during an appearance change')
        self.keyboard.type_text(
            'echo "$appearance_shell" > ~/.appearance-shell; /usr/bin/tvvt-desktop-probe --terminal-size > ~/.appearance-after\n')
        self.appearance = True

    def check_overview(self, window):
        # The probe is a solid-color XDG client. A scaled preview should
        # cover the center of the overview, including the lower third.
        def preview(secondary=False):
            deadline = time.monotonic() + 6
            while time.monotonic() < deadline:
                width, height, frame = self.frame(secondary=secondary)
                if (frame.count(bytes(window)) > width * height // 4 and
                        frame[(height - 146)*width*3:(height - 95)*width*3].count(bytes(window)) > width):
                    return
                time.sleep(.03)
            self.capture_path.write_bytes(f'P6\n{width} {height}\n255\n'.encode() + frame)
            raise RuntimeError(f'overview preview missing, secondary={secondary}')

        self.keyboard.key('meta_l-w')
        preview()
        # Drag from the window to the trailing empty workspace and open the
        # moved item. Its previous workspace may subsequently be collected.
        self.move_to(724, 400)
        def button(down):
            event = {'type': 'btn', 'data': {'button': 'left', 'down': down}}
            qmp_commands(self.qmp, [('input-send-event', {'events': [event]})])
            time.sleep(.08)
        button(True)
        self.move_to(382, 65)
        button(False)
        preview()
        self.keyboard.key('left')
        self.expect(window, visible=False)
        self.keyboard.key('right')
        preview()
        if self.extended:
            self.keyboard.key('shift-pgdn')
            preview(secondary=True)
            self.expect(window, visible=False)
            self.keyboard.key('shift-pgup')
            preview()
        self.keyboard.key('ret')
        self.expect(window)
        # Repeated toggles interrupt the opening transition.
        for _ in range(2):
            self.keyboard.key('meta_l-w')
            self.keyboard.key('esc')
        self.expect(window)

    def check_panel_renderer(self, log):
        if self.panel != 'quickshell':
            return
        backends = set(re.findall(r'TVVT scene graph=(\w+)', log))
        expected = 'opengl' if self.renderer == 'egl' else 'software'
        if backends != {expected}:
            raise RuntimeError(f'expected {expected} panel rendering, observed {backends}')

    def open_dashboard(self):
        width, height, _ = self.frame()
        self.move_to(width - 26, 20)
        self.button('left')
        # The capture fixture starts with the shipped Vector layout. The
        # ordinary desktop checks explicitly select Orbit before this call.
        canvas = (16, 25, 30) if self.capture else self.panels['quickshell'][1]
        self.expect(canvas, rows=(60, 700), minimum=16000)
        return width, height

    def dashboard_prompt(self, control):
        # Both actions require exclusive input. A request sent before unmapping
        # the grabbed popup fails with EBUSY.
        width, height = self.open_dashboard()
        right, y = {'run': (307, 126), 'sharing': (108, 192)}[control]
        self.move_to(width - right, y)
        self.button('left')
        top = (height - 92) // 4
        # Run opens the Quickshell overlay. Sharing still opens a trusted
        # compositor prompt with a full-width cyan rule near its top edge.
        if control == 'run':
            rule = dict(rgb=self.panels[self.panel][1], minimum=28000,
                        rows=(height // 5, height * 2 // 3))
        else:
            rule = dict(rgb=(104, 220, 236), minimum=width, rows=(top, top + 3))
        self.expect(**rule)
        return rule

    def check_bus_actions(self, *, loaded):
        # All three providers run in an ordinary desktop application. Confirm
        # remote method delivery via terminal pixels, not a panel-side hook.
        # Keep disjoint from the earlier USB markers (150..160), which
        # can still be visible in terminal scrollback.
        base = 200 if loaded else 100
        scenario = 'cpu+disk' if loaded else 'idle'

        def click(x, y, action, marker):
            self.move_to(x, y)
            offset = self.serial.stat().st_size
            start = time.monotonic()
            self.button('left')
            capture = time.monotonic()
            end = self.expect((18, 201, base + marker), minimum=200)
            clicks = re.findall(rb'Pointer button .*? released .*?dispatch_ns=(\d+)',
                                self.serial.read_bytes()[offset:])
            if len(clicks) != 1 or not int(clicks[0]):
                raise RuntimeError(f'invalid desktop dispatch samples for {action}: {clicks}')
            self.bus_timings.setdefault(scenario, {})[action] = dict(
                released=int(clicks[0]), host_press_to_marker_ms=(end - start) * 1000,
                host_capture_ms=(end - capture) * 1000)
            # Includes QMP input, compositor, bus routing, the terminal and
            # screendump polling. A functional upper bound, not an IPC timer.
            print(f'Desktop D-Bus {scenario} {action} press to marker {(end-start)*1e3:.1f} ms')

        self.keyboard.type_text('TUNIX_DBUS_TIMING=1 dbus-desktop-probe' +
                                (' --load' if loaded else '') + ' 3>>~/.bus-events\n')
        self.expect((18, 201, base), minimum=200)
        icon = (25, 207, 133)
        self.expect(icon, rows=(0, 40), minimum=90)
        width, height, pixels = self.frame()
        start = pixels.find(bytes(icon) * 8, width * 14 * 3, width * 24 * 3)
        if start < 0 or start % 3:
            raise RuntimeError('SNI icon not found in the panel')
        click(start // 3 % width + 5, 20, 'tray', 1)
        self.open_dashboard()
        self.expect(icon, rows=(150, height), minimum=90)
        _, _, pixels = self.frame()
        subprocess.run(['convert', 'ppm:-', str(self.serial.with_suffix('.applets.png'))],
                       input=f'P6\n{width} {height}\n255\n'.encode() + pixels, check=True)
        click(width - 193, 330, 'MPRIS', 2)
        click(width - 317, 241, 'notification', 4)
        self.expect((18, 201, base + 16), minimum=200)
        self.expect(icon, rows=(0, 40), minimum=40, visible=False)
        self.keyboard.key('esc')
        self.expect(self.panels[self.panel][1], rows=(60, 700), minimum=16000, visible=False)

    def collect_bus_times(self, text):
        # The shell dumps this private result file after the desktop exits.
        # Compare only same-guest monotonic timestamps. The host separately
        # measures how long it took the fixture to observe the changed frame.
        for base, scenario in ((100, 'idle'), (200, 'cpu+disk')):
            found = re.findall(rf'^bus-arrived {base} (\d+) (\d+) (\d+)$', text, re.MULTILINE)
            if len(found) != 1:
                raise RuntimeError(f'missing timing record for {scenario}: {found}')
            for action, when in zip(('tray', 'MPRIS', 'notification'), found[0]):
                sample = self.bus_timings[scenario][action]
                elapsed = int(when) - sample['released']
                if elapsed <= 0:
                    raise RuntimeError(f'inconsistent {scenario} {action} timestamps')
                sample['dispatch_to_app_ns'] = elapsed
                print(f'Desktop D-Bus {scenario} {action} release dispatch to app '
                      f'{elapsed / 1000:.1f} us, host capture {sample["host_capture_ms"]:.1f} ms')

    def check_desktop_bus(self):
        self.check_bus_actions(loaded=False)
        # A broker crash must not terminate the desktop or the user's PTY.
        # Its supervisor reopens the same address. Quickshell releases the
        # dead Qt connection on exit and a fresh panel claims the names.
        launches = self.serial.read_bytes().count(b'Desktop panel launched pid=')
        self.keyboard.type_text('sv kill "$XDG_RUNTIME_DIR/dbus-session"\n')
        deadline = time.monotonic() + 10
        while self.serial.read_bytes().count(b'Desktop panel launched pid=') == launches:
            if time.monotonic() >= deadline:
                raise RuntimeError('panel did not reconnect to the replacement session bus')
            time.sleep(.05)
        self.expect(self.panels[self.panel][1], panel=True)
        self.keyboard.type_text('dbus-send --session --print-reply --dest=org.freedesktop.Notifications '
                                '/org/freedesktop/Notifications org.freedesktop.Notifications.GetCapabilities '
                                "&& printf '\\033[48;2;18;201;132m                    \\033[0m\\n'\n")
        self.expect((18, 201, 132), minimum=200)
        # Keep the broker down longer than the compositor's panel restart
        # delay. The login and normal panel controls must remain usable.
        launches = self.serial.read_bytes().count(b'Desktop panel launched pid=')
        self.keyboard.type_text('sv -w 3 stop "$XDG_RUNTIME_DIR/dbus-session" && sleep 3 && '
                                "printf '\\033[48;2;64;169;131m                    \\033[0m\\n'\n")
        self.expect((64, 169, 131), timeout=10, minimum=200)
        self.expect(self.panels[self.panel][1], panel=True)
        if self.serial.read_bytes().count(b'Desktop panel launched pid=') != launches:
            raise RuntimeError('panel restarted while the session bus was unavailable')
        self.keyboard.type_text('sv up "$XDG_RUNTIME_DIR/dbus-session"\n')
        self.keyboard.type_text('for i in 1 2 3 4 5 6 7 8; do dbus-send --session --print-reply '
                                '--dest=org.freedesktop.Notifications /org/freedesktop/Notifications '
                                'org.freedesktop.Notifications.GetCapabilities >/dev/null 2>&1 && '
                                "{ printf '\\033[48;2;41;198;178m                    \\033[0m\\n'; break; }"
                                '; sleep 1; done\n')
        self.expect((41, 198, 178), timeout=12, minimum=200)
        self.check_bus_actions(loaded=True)
        print('PASS: TVVT notification replacement, action, MPRIS, tray, provider exit and bus restart under load')

    def check_quickshell(self):
        def record(name):
            width, height, pixels = self.frame()
            subprocess.run(['convert', 'ppm:-', str(self.serial.with_suffix(f'.{name}.png'))],
                           input=f'P6\n{width} {height}\n255\n'.encode() + pixels, check=True)
        width, height, _ = self.frame()
        color = self.panels[self.panel][1]
        # The real 40-logical-pixel layer must extend to y=49 at 125%.
        # Check physical pixels after a quarter turn as well. Qt's output
        # list, the panel geometry and the exclusive zone must all survive.
        initial = self.serial.read_bytes().count(b'Desktop panel launched pid=')
        self.move_to(width // 3, height // 3)
        self.keyboard.key('meta_l-f7')
        self.expect(color, rows=(45, 49), minimum=width)
        self.keyboard.key('meta_l-f9')
        deadline = time.monotonic() + 8
        while time.monotonic() < deadline:
            _, _, pixels = self.frame()
            if any(sum(pixels[at:at + 3] == bytes(color)
                       for at in range(3*x, len(pixels), 3*width)) > height // 2
                   for x in (2, width - 3)):
                break
            time.sleep(.03)
        else:
            raise RuntimeError('scaled Quickshell panel did not rotate onto the physical edge')
        self.keyboard.key('meta_l-f10')
        self.expect(color, rows=(45, 49), minimum=width)
        self.keyboard.key('meta_l-f8')
        self.expect(color, rows=(45, 49), minimum=width, visible=False)
        self.expect(color, rows=(38, 40), minimum=width)
        if self.serial.read_bytes().count(b'Desktop panel launched pid=') != initial:
            raise RuntimeError('a monitor scale or rotation change restarted the panel')
        self.open_dashboard()
        record('controls')
        self.move_to(width - 36, 81)
        self.button('left')
        self.expect(self.panels[self.panel][1], rows=(60, 700), minimum=16000, visible=False)

        # Orbit uses a centered clock and right-aligned status controls.
        # Exercise the actual popup grab and verify Escape returns to the bar.
        for name, x in [('calendar', width // 2), ('network', width - 112),
                        ('monitor', width - 290)]:
            self.move_to(x, 20)
            self.button('left')
            self.expect(color, rows=(60, 500), minimum=16000)
            if name == 'monitor':
                time.sleep(1.2)  # A process CPU delta needs two observations.
            record(name)
            self.keyboard.key('esc')
            self.expect(color, rows=(60, 500), minimum=16000, visible=False)

        for control in ('run', 'sharing'):
            rule = self.dashboard_prompt(control)
            record(control)
            self.keyboard.key('esc')
            self.expect(**rule, visible=False)

        # The live popup must own input. If 'x' reaches the terminal it
        # corrupts the command below. Escape must restore typing without a
        # second click, even when the next command changes the entire layer.
        self.open_dashboard()
        self.keyboard.key('x')
        self.keyboard.key('esc')
        self.expect(self.panels[self.panel][1], rows=(60, 700), minimum=16000, visible=False)
        for profile, color, scope in (
                ('bloom', (237, 240, 252), (height - 50, height)),
                ('vector', (16, 25, 30), (0, 36)),
                ('orbit', self.panels[self.panel][1], (0, 44))):
            self.keyboard.type_text(f'tvvt-shell --style {profile}\n')
            self.expect(color, panel=True, rows=scope)
            # The layer shell can repaint before the new exclusive zone has
            # been configured. Check the actual outside edge after the resize.
            edge = {'orbit': 39, 'vector': 28, 'bloom': height - 46}[profile]
            self.expect(color, rows=(edge, edge + 1), minimum=width // 2)
            record(profile)

    def aim_taskbar(self):
        # First task after the fixed navigation controls of each stock layout.
        # This mouse is relative. Position it once, outside the timed interval.
        point = {'quickshell': (212, 20), 'waybar': (152, 16)}[self.panel]
        self.move_to(*point)
        return point

    def check_taskbar(self, window):
        self.aim_taskbar()
        for label, visible in (('minimize', False), ('activate', True)):
            start = time.monotonic()
            self.button('left')
            try:
                observed = self.expect(window, visible=visible)
            except RuntimeError as error:
                raise RuntimeError(f'{self.panel} task {label} failed') from error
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
                if case == 'terminal-render':
                    # The last unpaced toplevel got focus. Click the exposed
                    # terminal without raising it over the competing clients.
                    # Keep the cursor clear of the RFB sample at x + 15.
                    self.move_to(at // 3 % width + 30, at // 3 // width + 3)
                    self.button('left')
                task = self.aim_taskbar if self.panel_profile and case.startswith('gui-') else None
                self.measure(at // 3 % width + 15, at // 3 // width, case=case, samples=samples,
                             task=task)
                self.keyboard.key(retire)  # Let the client retire its test surfaces.
                return
        self.capture_path.write_bytes(f'P6\n{width} {height}\n255\n'.encode() + pixels)
        raise RuntimeError('latency client never painted its sample patch')

    def apply_scale(self, color):
        """Exercise a normal output shortcut before warmup. Check the actual front."""
        def height():
            width, lines, frame = self.frame()
            if not self.scanout:
                self.scanout = (width, lines)
            elif (width, lines) != self.scanout:
                raise RuntimeError(f'expected {self.scanout}, observed {width}x{lines}')
            row = width * 3
            # Use the contiguous background near the top, ignoring the
            # one-pixel border, clock, active tasks and other widgets.
            for i in range(1, len(frame) // row):
                if frame[i * row:(i + 1) * row].count(bytes(color)) < width // 8:
                    return i
            raise RuntimeError('could not find the bottom edge of the panel')

        before = height()
        if self.scale != 100:
            self.keyboard.key('meta_l-f7')
        target = round(before * self.scale / 100)
        deadline = time.monotonic() + 10
        while time.monotonic() < deadline:
            actual = height()
            if abs(actual - target) <= 2 and (actual > before or self.scale == 100):
                (self.results / 'output-scale.json').write_text(json.dumps(dict(
                    percent=self.scale, scanout=self.scanout, panel_before=before,
                    panel_after=actual)) + '\n')
                return
            time.sleep(.1)
        raise RuntimeError(f'{self.scale}% expected a panel near {target}px, got {actual}px')

    def measure_desktop(self):
        # Interactive replays keep the installed Vector theme. The functional
        # profile below switches Quickshell to Orbit before testing controls.
        color = (16, 25, 30) if self.panel == 'quickshell' else self.panels[self.panel][1]
        self.expect(color, panel=True, timeout=15)
        if self.scale != 100 or self.scanout:
            self.apply_scale(color)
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
                workers = self.workers if load in ('cpu', 'loaded', 'render') else int(load in ('io', 'gpu'))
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
            for shape in ('fixed' if self.panel_profile else 'window', 'fullscreen'):
                self.keyboard.type_text(
                    f'/usr/bin/glfw-interop --animate {shape} {self.animation} {self.scale}'
                    ' >> "$LATENCY_REPORT"'
                    ' && printf "\\033[48;2;22;77;144m            \\033[0m\\n"\n')
                self.expect((22, 77, 144), minimum=128, timeout=30)
                self.keyboard.type_text("printf '\\033[2J\\033[H'\n")
                self.expect((22, 77, 144), visible=False, minimum=128)

    def shell_lock_test(self, text, observed):
        """A private panel may request a lock but never authorize dismissal."""
        if 'desktop probe failed at' in observed:
            raise RuntimeError(observed[-520:])
        if self.stage == 5 and has_shell_prompt(observed):
            self.after = len(text)
            gpu = ' --gpu' if self.renderer == 'egl' else ''
            self.keyboard.type_text(
                f'TVVT_SHELL_CHECK=1 TVVT_LOCK_STYLE=console TVVT_BLANK_SECONDS=1 TUNIX_DESKTOP_DEBUG=1 '
                f'startwayland --desktop{gpu} --no-terminal --panel /usr/bin/tvvt-desktop-probe; '
                'echo shell-policy:$?\n')
            self.stage = 51
        elif self.stage == 51 and 'TVVT hidden inhibitor idled' in observed:
            if 'TVVT visible inhibitor active' not in observed or 'retired for idle' in observed:
                raise RuntimeError('visible idle inhibitor did not protect the presentation')
            self.keyboard.key('shift')
            self.stage = 52
        elif self.stage == 52 and 'TVVT panel restarted on protected seat' in observed:
            if 'TVVT shell requested unlock without credentials' not in observed:
                raise RuntimeError('panel restarted without confirming coverage')
            self.expect_protected()
            self.keyboard.type_text('denied\n')
            self.expect_protected(denied=True)
            self.keyboard.key('ret')
            self.stage = 53
        elif self.stage == 53 and observed.count('All native outputs ready') >= 2:
            self.keyboard.key('ctrl-alt-backspace')
            self.stage = 54
        elif self.stage == 54 and has_shell_prompt(observed):
            if 'shell-policy:0' not in observed.splitlines():
                raise RuntimeError('shell lock qualification failed: ' + observed[-440:])
            self.shell_verified = True
            self.stage = 5

    def guard_test(self, text):
        targets = ('user-srv', 'tvvt-wc', 'tunix-greeter', 'display-srv', 'virtio-gpu-drv')
        observed = text[self.after:].replace('\r', '')
        if not self.shell_verified:
            return self.shell_lock_test(text, observed)
        target = targets[len(self.failures)]
        if self.stage == 5 and has_shell_prompt(observed):
            self.after = len(text)
            gpu = ' --gpu' if self.renderer == 'egl' else ''
            self.keyboard.type_text(
                f'tvvt-desktop-probe --crash-guard {target} & TVVT_LOCK_STYLE=console TVVT_BLANK_SECONDS=1 TVVT_LOCK_SECONDS=2 '
                f'TUNIX_DESKTOP_DEBUG=1 startwayland --desktop{gpu}; echo protected-exit:$?\n')
            self.stage = 6
        elif self.stage == 6 and 'All seat scanouts retired for idle' in observed:
            if target == 'user-srv':
                self.keyboard.key('shift')
                self.stage = 60
                return
            self.expect_protected()
            self.stage = 7
        elif self.stage == 60 and observed.count('All seat scanouts retired for idle') >= 2:
            self.expect_protected()
            self.stage = 7
        elif self.stage == 7 and f'protected crash: {target}' in observed:
            if target in ('tunix-greeter', 'display-srv', 'virtio-gpu-drv') and 'restarted with protected login' not in observed:
                return
            if target == 'user-srv' and 'signed account service ready' not in observed:
                return
            time.sleep(.4)
            self.expect_protected()
            self.keyboard.key('ctrl-alt-f12')
            self.keyboard.type_text('denied\n')
            self.expect_protected(denied=True)
            self.keyboard.key('ret')
            time.sleep(.55)
            if target == 'user-srv':
                self.keyboard.key('ctrl-alt-backspace')
            self.keyboard.type_text('echo guard-recovered\n')
            self.stage = 8
        elif self.stage == 8 and 'guard-recovered' in observed.splitlines() and has_shell_prompt(observed):
            self.failures.append(target)
            self.done = len(self.failures) == len(targets)
            self.stage = 5

    def tick(self, text):
        if self.done:
            return
        if self.guard and self.stage >= 5:
            return self.guard_test(text)
        if (self.guard or self.settings_demo or
                (self.loads and (not self.geany or self.tuning))) and self.stage < 5:
            # Only use this on a disposable image configured for demo login.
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
        if self.capture:
            self.capture_test(text, observed)
            return
        if (self.suite == 'accounts' and self.stage == 5
                and '--- Type one of the keys in parentheses ---' in observed):
            # The accounts fixture includes the production zsh port. Accept
            # its empty .zshrc for this freshly provisioned login only.
            self.after = len(text)
            self.keyboard.key('0')
            return
        if self.stage == 5 and has_shell_prompt(observed):
            self.after = len(text)
            gpu = ' --gpu' if self.renderer == 'egl' else ''
            desktop = '' if self.panel in ('waybar', 'quickshell') else ' --desktop'
            panel = ' --panel ' + self.panels['gtk'][0] if self.panel == 'gtk' else ''
            delay = 'TUNIX_TEST_SLOW_FOLLOWERS=1 ' if self.delay_followers else ''
            if self.bus:
                delay += 'TUNIX_W9_TRACE=1 '
            if self.panel not in ('quickshell', 'waybar') or self.suite in ('settings', 'display', 'sound', 'xwayland', 'layout'):
                delay += 'TVVT_LOCK_STYLE=console '
            if self.suite and self.suite.startswith('launcher'):
                sync += 'TVVT_LOCK_STYLE=console TUNIX_LAUNCHER_TRACE=1 '
            if self.suite and self.suite.endswith('-benchmark'):
                sync += 'TUNIX_PANEL_PROFILE=1 TUNIX_PANEL_IDLE_S=3 '
            if self.suite == 'xwayland':
                from xwayland_fixture import prepare_xwayland
                prepare_xwayland(self)
            if self.panel == 'quickshell':
                self.keyboard.type_text(
                    'mkdir -p ~/.config/tvvt-wc; '
                    'printf "%s\\n" "Super+F7 = scale 125" "Super+F8 = scale 100" '
                    '"Super+F9 = rotate 90" "Super+F10 = rotate 0" > ~/.config/tvvt-wc/shortcuts.conf; ')
            # Per-frame console logging is expensive on graphical guests.
            # Workload traces and final stats have their own opt-in flags.
            debug = '' if self.suite and self.suite.endswith('-benchmark') else 'TUNIX_DESKTOP_DEBUG=1 '
            self.keyboard.type_text(
                f'{sync}{delay}TUNIX_DESKTOP_PROFILE=1 {debug}startwayland{desktop}{gpu}{panel}; echo desktop-exit:$?\n')
            self.stage += 1
        elif self.stage == 6 and 'Tunix native desktop ready' in observed:
            # The compositor publishes its socket before the TVVT PTY maps.
            self.expect((0, 0, 0))
            time.sleep(.35)
            if self.panel in self.panels:
                # Check the fresh account before selecting the 40 px Orbit
                # geometry used by the scaling and pointer checks below.
                if self.panel == 'quickshell':
                    self.expect((16, 25, 30), panel=True, timeout=15)
                    self.keyboard.type_text('tvvt-shell --style orbit\n')
                self.expect(self.panels[self.panel][1], panel=True, timeout=15)
            if self.suite:
                from desktop_apps_fixture import exercise
                if self.measure:
                    self.measure('measurement_start')
                exercise(self)
                if self.measure:
                    self.measure('measurement_end')
                self.keyboard.key('ctrl-alt-backspace')
                self.stage = 7
                return
            if self.panel == 'waybar':
                self.expect_clock()
            if self.panel == 'quickshell':
                self.check_quickshell()
                if self.bus:
                    from media_fixture import check_media
                    check_media(self)
                    self.check_desktop_bus()
            if self.extended:
                self.check_extension()
                self.check_terminal_focus()
            if self.apps:
                self.check_terminal_damage()
                self.check_htop()
            if self.panel in ('waybar', 'quickshell'):
                self.check_appearance()
            self.keyboard.type_text('/usr/bin/tvvt-desktop-probe --native-window &\n')
            self.expect(window)
            if self.appearance:
                self.expect((220, 233, 251), minimum=1800)
                self.expect((192, 97, 203), minimum=700, rows=(150, 750))
            self.check_overview(window)
            if self.hotplug:
                self.check_hotplug(window)
            earlier = self.serial.read_bytes().count(b'All native outputs ready')
            self.keyboard.key('ctrl-alt-f12')
            self.expect(window, visible=False)
            self.keyboard.key('ctrl-alt-f12')
            self.expect(window)
            self.await_resume(earlier)
            self.check_lock(window)
            if self.panel in ('waybar', 'quickshell'):
                self.check_taskbar(window)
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
            if self.panel in ('waybar', 'quickshell'):
                # The task and any accelerated client have retired. The bar's
                # clock and the terminal cursor can still cause small updates.
                time.sleep(.25)
                before = self.serial.read_bytes().count(b'Native output present')
                time.sleep(1)
                self.idle_presents = self.serial.read_bytes().count(b'Native output present') - before
                if self.idle_presents > 8:
                    raise RuntimeError(f'native output presented {self.idle_presents} frames while idle')
                color = self.panels[self.panel][1]
                bar_pid = re.findall(rb'Desktop panel launched pid=(\d+)', self.serial.read_bytes())[-1]
                kill = 'kill -KILL ' + bar_pid.decode() + '\n'
                if self.panel == 'quickshell':
                    # A live selection must survive loss of the panel
                    # process while its popup holds the keyboard grab.
                    self.keyboard.type_text('tvvt-shell --style vector\n')
                    color = (16, 25, 30)
                    self.expect(color, panel=True)
                    self.move_to(self.frame()[0] - 20, 15)
                    self.keyboard.type_text('/usr/bin/sleep 3; ' + kill)
                    self.button('left')
                    self.expect(color, rows=(60, 700), minimum=16000)
                else:
                    self.keyboard.type_text(kill)
                self.expect(color, visible=False, panel=True)
                self.expect(color, panel=True, timeout=15)
                if self.panel == 'quickshell':
                    self.keyboard.type_text('tvvt-shell --style orbit\n')
                    self.expect(self.panels[self.panel][1], panel=True)
            self.keyboard.key('ctrl-alt-backspace')
            self.stage += 1
        elif self.stage == 7 and has_shell_prompt(observed):
            if 'desktop-exit:0' not in observed.splitlines():
                raise RuntimeError('native TVVT session failed: ' + observed)
            self.check_panel_renderer(observed)
            self.collect_frames(observed)
            if self.suite:
                from desktop_apps_fixture import collect
                collect(self)
                self.done = True
                return
            self.expect(window, visible=False)
            self.after = len(text)
            gpu = ' --gpu' if self.renderer == 'egl' else ''
            self.keyboard.type_text(
                ('cat ~/.bus-events; rm ~/.bus-events; ' if self.bus else '') +
                ('cat ~/.config/tunix-desktop/appearance.conf ~/.config/tvvt-wc/shortcuts.conf; '
                 'grep ^iconTheme= ~/.config/tvvt-shell/settings.ini; '
                 'echo login-panel:$(cat ~/.config/tvvt-wc/panel); '
                 'echo appearance-shell:$(cat ~/.appearance-shell); '
                 'echo appearance-grid:$(cat ~/.appearance-before):$(cat ~/.appearance-after); '
                 if self.appearance else '') +
                f'{sync}TUNIX_DESKTOP_DEBUG=1 startwayland --desktop --no-terminal{gpu}; echo desktop-exit:$?\n')
            self.stage += 1
        elif self.stage == 8 and 'Tunix native desktop ready' in observed:
            if self.bus:
                self.collect_bus_times(observed)
            if self.appearance:
                grid = re.search(r'^appearance-grid:(\d+ \d+):(\d+ \d+)$', observed, re.MULTILINE)
                reduced = self.extended and self.renderer == 'pixman'
                for value in ('shadows=off' if reduced else 'shadows=on',
                              'reduced_motion=on' if reduced else 'reduced_motion=off',
                              'big_terminal=on', 'waybar=default', 'decorations=light', 'frame_style=vector', 'accent=#c061cb',
                              'terminal.key.page_up=Ctrl+Shift+u', 'Ctrl+Alt+y = files', 'Super+e = off',
                              'iconTheme=Papirus', 'cursor_theme=Vimix-white-cursors',
                              'terminal.antialias=mono', 'terminal.pixels=13', 'terminal.bold=1', 'terminal.bold_bright=0',
                              'terminal.history_bytes=2097152', 'terminal.background=#3e204c',
                              'terminal.foreground=#e0e1ff', 'appearance-shell:alive', 'login-panel:none'):
                    if value not in observed.splitlines():
                        raise RuntimeError(f'TVVT Settings did not save {value}: {observed}')
                if not grid or grid[1] == grid[2]:
                    raise RuntimeError(f'TVVT did not resize its running PTY: {observed}')
            pid = re.findall(r'Desktop compositor launched pid=(\d+)', observed)[-1]
            self.check_static_session()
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
            # A terminal exit leaves the session running. Retire it explicitly.
            self.keyboard.key('ctrl-alt-backspace')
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
            if self.panel_profile:
                sync += f'TUNIX_PANEL_PROFILE=1 TUNIX_PANEL_IDLE_S={self.panel_profile} '
            if self.force_compose:
                sync += 'WLR_SCENE_DISABLE_DIRECT_SCANOUT=1 '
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
                report, redirect = '$HOME/.w9-report', ''
                finish = 'cat "$HOME/.w9-report" 2>/dev/null'
                if self.key_files:
                    report, console = self.key_files
                    redirect = f' >{console}'
                    # Preserve both files and their directory entries before
                    # the disposable guest is stopped for offline inspection.
                    finish = f'/usr/bin/sync {report} {console} /var || s=1'
                command = (f'{settings}LATENCY_REPORT={report} {trace}{sync}'
                           f'TUNIX_DESKTOP_PROFILE=1 startwayland{gpu}{redirect}; '
                           f's=$?; {finish}; echo benchmark-desktop:$s')
            if self.scale != 100:
                command = ('mkdir -p ~/.config/tvvt-wc && '
                           f'echo Super+F7 = scale {self.scale} > ~/.config/tvvt-wc/shortcuts.conf && '
                           + command)
            self.keyboard.type_text(command + '\n')
            self.stage += 1
        elif self.stage == 6 and ('Tunix native desktop ready' in observed or
                                  (self.key_files and 'WCPANEL ' in observed)):
            if self.panel_profile:
                sample = re.search(r'^WCPANEL (.+)\n', observed, re.MULTILINE)
                if not sample:
                    return
                self.panel_idle = {k: int(v) for k, v in re.findall(r'(\w+)=(\d+)', sample[1])}
                if (self.panel_idle.get('window_s') != self.panel_profile or
                        self.panel_idle.get('elapsed_ns', 0) < self.panel_profile * 10**9 - 10**8):
                    raise RuntimeError(f'incomplete panel idle sample: {sample[1]}')
                if not self.key_files:
                    self.check_panel_renderer(observed)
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
            if self.panel_profile and observed.count('WCPANEL ') != 1:
                raise RuntimeError('panel relaunched during measurement')
            if 'benchmark-desktop:0' not in observed.splitlines():
                raise RuntimeError('interactive desktop did not close cleanly: ' + observed)
            self.collect_frames(observed)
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
                collect(observed, self.results, self.geany, self.expected_renderer)
            elif self.game is not None:
                from desktop_game_latency import collect
                collect(observed, self.results, self.game, self.interactive_samples, self.game_delay)
            elif self.key_files:
                # Validate the renderer and full trace after disk retirement.
                self.key_log = observed
            elif self.key_latency:
                from wayland_key_latency import collect_tunix
                collect_tunix(observed, self.results, self.loads, self.workers, self.w9_trace)
                if 'glmark' in self.loads:
                    from glmark_report import collect_glmark
                    collect_glmark(observed, self.results, self.expected_renderer)
            elif self.loads:
                from wayland_w9 import collect
                collect(observed, self.results, self.loads, self.interactive_samples,
                        self.workers, self.w9_trace, self.animation)
            self.done = True

    def collect_panel_keys(self, raw):
        """Read the stopped fixture's root partition without mounting it on the host."""
        from wayland_key_latency import collect_tunix
        text = self.key_log
        for path, output in zip(self.key_files, ('w9-keys.log', 'w9-compositor.log'), strict=True):
            data = subprocess.check_output(['debugfs', '-R', 'cat ' + path, str(raw)])
            if not data:
                raise RuntimeError(f'empty keyboard benchmark output: {path}')
            (self.results / output).write_bytes(data)
            text += '\n' + data.decode(errors='replace').replace('\r', '')
        if 'Tunix native desktop ready' not in text:
            raise RuntimeError('missing desktop startup record')
        self.check_panel_renderer(text)
        collect_tunix(text, self.results, self.loads, self.workers, self.w9_trace)

    def capture_test(self, text, observed):
        if 'desktop probe failed' in observed:
            raise RuntimeError(observed[-1400:])
        if self.stage == 5 and has_shell_prompt(observed):
            self.after = len(text)
            gpu = ' --gpu' if self.renderer == 'egl' else ''
            desktop = '' if self.panel == 'quickshell' else ' --desktop'
            self.keyboard.type_text(
                'mkdir -p ~/.config/tvvt-wc; echo Super+F9 = rotate 90 > ~/.config/tvvt-wc/shortcuts.conf; '
                f'TVVT_LOCK_STYLE=console TUNIX_DESKTOP_DEBUG=1 startwayland{desktop}{gpu}; echo capture-exit:$?\n')
            self.stage = 6
        elif self.stage == 6 and 'Tunix native desktop ready' in observed:
            self.check_extension()
            if self.panel == 'quickshell':
                self.expect((16, 25, 30), panel=True, timeout=15)
            time.sleep(.25)
            self.keyboard.key('print')
            time.sleep(.65)
            self.move_to(60, 72)
            self.keyboard.key('meta_l-shift-s')
            time.sleep(.15)
            for down in (True, False):
                events = [{'type': 'btn', 'data': {'down': down, 'button': 'left'}}]
                qmp_commands(self.qmp, [('input-send-event', {'events': events})])
                if down:
                    time.sleep(.06)
                    events = [{'type': 'rel', 'data': {'axis': a, 'value': n}}
                              for a, n in [('x', 92), ('y', 44)]]
                    qmp_commands(self.qmp, [('input-send-event', {'events': events})])
                time.sleep(.1)
            self.keyboard.key('meta_l-spc')
            time.sleep(.2)
            if self.hotplug:
                # Establish the original UI info before exercising removal.
                self.change_viewer(1, 1280, 800, None)
            command = 'tvvt-desktop-probe --capture' + ('-unplug' if self.hotplug else '')
            if self.panel == 'quickshell':
                # Plain text searches for apps. Run the probe without a PTY
                # so its progress markers stay on the fixture's serial log.
                self.keyboard.type_text('>' + command)
                self.keyboard.key('shift-ret')
            else:
                self.keyboard.type_text(command + '\n')
            self.stage = 7
        elif self.stage in (7, 8, 9, 11, 13):
            case, key = {7: ('deny', 'esc'), 8: ('still', 'alt-y'),
                         9: ('stream', 'alt-s'), 11: ('rotate', 'alt-s'), 13: ('lock', 'alt-s')}[self.stage]
            if f'capture request {case} ' in observed:
                time.sleep(.3)
                self.keyboard.key(key)
                self.stage += 1
        elif self.stage == 10 and 'capture waiting stream' in observed:
            # No further frame request. The stalled client must not block
            # a visible change or the compositor-owned permissions dialog.
            self.keyboard.type_text('echo running\n')
            if self.panel == 'quickshell':
                self.dashboard_prompt('sharing')
            else:
                self.keyboard.key('meta_l-shift-p')
            time.sleep(.35)
            self.keyboard.key('alt-y')
            self.stage = 17 if self.hotplug else 11
        elif self.stage == 17 and 'capture request unplug ' in observed:
            time.sleep(.3)
            self.keyboard.key('alt-s')
            self.stage = 18
        elif self.stage == 18 and 'capture waiting unplug' in observed:
            self.change_viewer(1, 0, 0, rb'Disconnected TUNIX-')
            self.stage = 19
        elif self.stage == 19 and 'capture stopped unplug' in observed:
            # Reconnect the same slot. An old approval cannot follow it.
            self.change_viewer(1, 1280, 800, rb'Monitor .* logical=1280x800')
            self.stage = 11
        elif self.stage == 12 and 'capture waiting rotate' in observed:
            self.keyboard.key('meta_l-f9')
            self.stage = 13
        elif self.stage == 14 and 'capture waiting lock' in observed:
            self.keyboard.key('meta_l-l')
            self.expect_protected()
            self.keyboard.type_text(self.password + '\n')
            self.stage = 15
        elif self.stage == 15 and 'capture qualified' in observed:
            time.sleep(.65)
            self.keyboard.key('print')
            time.sleep(.65)
            self.keyboard.key('ctrl-alt-backspace')
            self.stage = 16
        elif self.stage == 16 and 'capture-exit:0' in observed and has_shell_prompt(observed):
            self.done = True

    def verify_screenshots(self, raw):
        import zlib
        directory = '/home/tester/Pictures'
        def debugfs(cmd):
            return subprocess.check_output(['debugfs', '-R', cmd, str(raw)])
        names = re.findall(r'Screenshot-[\d-]+\.png', debugfs('ls -p ' + directory).decode())
        self.dimensions = []
        for name in names:
            png = debugfs(f'cat {directory}/{name}')
            assert png.startswith(b'\x89PNG\r\n\x1a\n')
            pixels, offset = bytearray(), 8
            while offset < len(png):
                size = int.from_bytes(png[offset:offset + 4], 'big')
                chunk = png[offset + 4:offset + 8 + size]
                offset += 12 + size
                assert zlib.crc32(chunk) == int.from_bytes(png[offset - 4:offset], 'big')
                if chunk.startswith(b'IHDR'):
                    assert chunk[12:14] == b'\x08\x02'
                    width = int.from_bytes(chunk[4:8], 'big')
                    height = int.from_bytes(chunk[8:12], 'big')
                elif chunk.startswith(b'IDAT'):
                    pixels += chunk[4:]
            assert chunk == b'IEND' and len(zlib.decompress(pixels)) == (3 * width + 1) * height
            self.dimensions.append((width, height))
        if sorted(self.dimensions) != [(93, 45), (1080, 1920), (1920, 1080)]:
            raise RuntimeError(f'unexpected full or selected screenshot: {self.dimensions}')

    def report(self):
        if self.suite == 'display':
            return dict(renderer=self.renderer, panel=self.panel, text_restored=True,
                        layouts=self.configurations)
        if self.suite == 'layout':
            return dict(renderer=self.renderer, panel=self.panel, editor=True, text_restored=True,
                        hot_reload=True, cross_output=self.extended, hotplug=self.hotplug,
                        cancel_on_lock=not self.hotplug)
        if self.suite == 'settings':
            return dict(renderer=self.renderer, panel=self.panel,
                        authenticated_user='root' if self.settings_demo else 'tester',
                        clock=True, fonts=True, text_restored=True)
        if self.suite == 'accounts':
            return dict(renderer=self.renderer, panel=self.panel, authenticated_user='tester',
                        sudo_pty=True, interactive_zsh=True, job_control=True,
                        desktop_environment_removed=True, text_restored=True)
        if self.capture:
            return dict(renderer=self.renderer, screenshots=self.dimensions, extended=self.extended,
                        review='dashboard' if self.panel == 'quickshell' else 'shortcut',
                        denied=True, one_shot=True, revoked=True, stalled=True, rotated=True, revoked_by_lock=True,
                        revoked_by_unplug=self.hotplug)

        if self.guard:
            return dict(reprotected=self.failures, private_panel=self.shell_verified, wrong_password_denied=True, vt_locked=True,
                        extended=self.extended, renderer=self.renderer)
        if self.interactive_samples:
            return dict(renderer=self.renderer, extended=self.extended, panel=self.panel, samples_per_case=self.interactive_samples,
                        loaded_workers=self.workers, loads=self.loads, tuning=self.tuning,
                        synchronous_present=self.sync_present, damage_uploads=self.damage_uploads,
                        panel_idle=self.panel_idle,
                        taskbar_cycles=self.interactive_samples if self.panel_profile and not self.key_latency else 0,
                        output_frames=self.frame_stats, force_compose=self.force_compose,
                        text_restored=True)
        return dict(renderer=self.renderer, extended=self.extended, hotplug=self.hotplug, authenticated_user='tester', terminal_wayland_launch=True,
                    terminal_focus_checked=self.extended, output_frames=self.frame_stats,
                    native_scanout=True, vt_roundtrip=True, protected_unlock=True, overview=True, text_restored=True,
                    synchronous_present=self.sync_present,
                    accelerated_client=self.renderer == 'egl', panel=self.panel,
                    scaled_rotated_panel=self.panel == 'quickshell',
                    popup_keyboard_recovered=self.panel == 'quickshell',
                    recovered_preferences=self.panel == 'quickshell',
                    bus_timings=self.bus_timings, taskbar_observed_ms=self.latency,
                    idle_presents_per_second=self.idle_presents,
                    static_presents_per_second=self.static_presents, launcher_without_panel=True,
                    htop_alt_screen_cycles=self.htop_cycles, compositor_crash_recovered=True,
                    appearance_live_panel=self.appearance)
