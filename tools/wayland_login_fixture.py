"""Exercise production display policy from authenticated physical foreground jobs."""
import tempfile
import time
from pathlib import Path

from iommu_test import qmp_commands
from login_fixture import LoginFixture
from terminal_fixture import has_shell_prompt


class GraphicalLoginFixture(LoginFixture):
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
            command("startwayland -- /bin/sh -c 'echo graphical-user:$USER'; echo wl-exit:$?")
        elif self.stage == 6 and prompt:
            if '\ngraphical-user:tester\n' not in observed or '\nwl-exit:0\n' not in observed:
                raise RuntimeError('user compositor launch failed: ' + observed)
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
        return dict(physical_sessions=['tester', 'root'], background_refused=True, detached_refused=True, foreground_revoked=True, vt_switch_pixels=True, text_restored=True, compositor_crash=True, policy_restart=True, suspended_policy_restart=True)


class BootGreeterFixture(GraphicalLoginFixture):
    """Drive the rendered prompt, including a rejected password and logout."""
    def label(self):
        import re
        if not hasattr(self, 'glyphs'):
            font = Path(__file__).resolve().parents[1] / 'include/tunix/font8x8.h'
            self.glyphs = {}
            for line in font.read_text().splitlines():
                scalar = re.search(r'U\+([0-9A-Fa-f]+)', line)
                glyph = re.findall(r'0x([0-9A-Fa-f]{2})', line.split('//')[0])
                if scalar and len(glyph) == 8 and 32 <= int(scalar[1], 16) < 127:
                    self.glyphs[bytes(int(v, 16) for v in glyph)] = chr(int(scalar[1], 16))
        with tempfile.TemporaryDirectory() as directory:
            capture = Path(directory) / 'output.ppm'
            qmp_commands(self.qmp, [('screendump', {'filename': str(capture)})])
            _, size, _, pixels = capture.read_bytes().split(b'\n', 3)
        width, height = map(int, size.split())
        if pixels[:3] != bytes((23, 53, 74)):
            return ''
        x, y = width // 5, height // 3 + 36
        label = ''
        while x + 16 <= width:
            rows = bytes(sum((pixels[3 * ((y + 2 * row) * width + x + 2 * col)] == 0xe3) << col
                             for col in range(8)) for row in range(8))
            label += self.glyphs.get(rows, '?')
            x += 16
        return label.rstrip()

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
            self.expect_output(True)
            self.keyboard.key('ctrl-alt-backspace')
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
            self.done = True

    def report(self):
        return dict(graphical_firstboot=True, wrong_password_refused=True, session_started=True,
                    fresh_greeter_after_logout=True, text_vt_login=True)
