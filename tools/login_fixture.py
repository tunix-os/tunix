# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Keyboard-driven fresh-image provisioning/login, using disposable test phrases."""
import contextlib
import re
import time

from qemu_affinity import Qmp
from terminal_fixture import Keyboard, has_shell_prompt, verify_display


class LoginKeyboard(Keyboard):
    """Use one QMP connection per line and release it between terminal actions."""
    def __init__(self, qmp, process):
        super().__init__(qmp)
        self.qmp, self.process = qmp, process

    def type_text(self, value):
        with contextlib.closing(Qmp(self.qmp, self.process)) as control:
            Keyboard(self.qmp, command=control.command).type_text(value)


class LoginFixture:
    def __init__(self, qmp, serial, uefi=False, process=None):
        self.keyboard = LoginKeyboard(qmp, process) if process is not None else Keyboard(qmp)
        self.qmp, self.serial, self.uefi = qmp, serial, uefi
        self.vt = 1
        self.interrupted_password = False
        self.stage = 0
        self.after = 0
        self.done = False
        self.password = 'gui-fixture-phrase'

    def advance(self, text, fragment, value):
        if fragment not in text[self.after:]:
            return False
        self.after = len(text)
        self.keyboard.type_text(value + '\n')
        self.stage += 1
        return True

    def tick(self, text):
        if self.done:
            return
        phases = [
            ('Administrator name: ', 'tester'),
            ('New password: ', self.password),
            ('Retype password: ', self.password),
            (' login: ', 'tester'),
            ('Password: ', 'wrong-fixture-phrase'),
            (' login: ', 'tester'),
            ('Password: ', self.password),
        ]
        if self.stage < len(phases):
            if self.stage == 5 and 'Login incorrect.' not in text[self.after:]:
                return
            self.advance(text, *phases[self.stage])
            return
        observed = text[self.after:].replace('\r', '')
        if self.stage == 7 and has_shell_prompt(observed):
            self.after = len(text)
            self.keyboard.type_text('ps -p $$ -o uid=; pwd; echo identity:$USER:$LOGNAME\n')
            self.stage += 1
        elif self.stage == 8 and has_shell_prompt(observed):
            if not any(line.strip() == '1000' for line in observed.splitlines()) or '\n/home/tester\n' not in observed or '\nidentity:tester:tester\n' not in observed:
                raise RuntimeError('login credentials/environment mismatch: ' + observed)
            self.after = len(text)
            self.keyboard.type_text('if cat /etc/shadow; then echo PRIVACY-FAILED; else echo privacy-ok; fi\n')
            self.stage += 1
        elif self.stage == 9 and has_shell_prompt(observed):
            if '\nprivacy-ok\n' not in observed or '\nPRIVACY-FAILED\n' in observed:
                raise RuntimeError('nonroot shadow access check failed')
            self.after = len(text)
            self.keyboard.type_text('exit\n')
            self.stage += 1
        elif self.stage == 10:
            self.advance(text, ' login: ', 'tester')
        elif self.stage == 11:
            self.advance(text, 'Password: ', self.password)
        elif self.stage == 12 and has_shell_prompt(observed):
            if self.password in text or 'wrong-fixture-phrase' in text:
                raise RuntimeError('password was echoed into terminal output')
            self.after = len(text)
            self.keyboard.type_text('passwd\n')
            self.stage = 20
        elif self.stage == 20 and 'Current password: ' in observed:
            self.after = len(text)
            if not self.interrupted_password:
                self.interrupted_password = True
                self.keyboard.type_text('sensitive-fragment')
                self.keyboard.key('ctrl-c')
                self.stage = 24
            else:
                self.keyboard.type_text(self.password + '\n')
                self.stage = 21
        elif self.stage == 21:
            if self.advance(text, 'New password: ', 'changed-fixture-phrase'):
                self.stage = 22
        elif self.stage == 22:
            if self.advance(text, 'Retype password: ', 'changed-fixture-phrase'):
                self.stage = 23
        elif self.stage == 23 and has_shell_prompt(observed):
            if 'Password updated.' not in observed:
                raise RuntimeError('own password change did not complete: ' + observed)
            self.password = 'changed-fixture-phrase'
            self.after = len(text)
            self.keyboard.type_text('groupadd gui-admin-check; echo admin-result:$?; ps -p $$ -o uid=\n')
            self.stage = 26
        elif self.stage == 26:
            if self.advance(text, 'Administrator password: ', self.password):
                self.stage = 27
        elif self.stage == 27 and has_shell_prompt(observed):
            if '\nadmin-result:0\n' not in observed or not any(line.strip() == '1000' for line in observed.splitlines()):
                raise RuntimeError('account administration did not retain nonroot credentials: ' + observed)
            self.after = len(text)
            self.keyboard.type_text('passwd root\n')
            self.stage = 28
        elif self.stage == 28 and self.advance(text, 'Administrator password: ', self.password):
            self.stage = 29
        elif self.stage == 29 and self.advance(text, 'New password: ', 'fixture-root-phrase'):
            self.stage = 30
        elif self.stage == 30 and self.advance(text, 'Retype password: ', 'fixture-root-phrase'):
            self.stage = 31
        elif self.stage == 31 and has_shell_prompt(observed):
            if 'Password updated.' not in observed:
                raise RuntimeError('machine administrator could not set the locked root password')
            self.after = len(text)
            self.keyboard.type_text('export VT_MARK=first; echo vt-one-ready\n')
            self.stage = 13
        elif self.stage == 24 and has_shell_prompt(observed):
            if 'sensitive-fragment' in text:
                raise RuntimeError('interrupted password was echoed')
            self.after = len(text)
            self.keyboard.type_text('echo echo-restored\n')
            self.stage = 25
        elif self.stage == 25 and has_shell_prompt(observed):
            if '\necho-restored\n' not in observed:
                raise RuntimeError('echo was not restored after interrupted password')
            self.after = len(text)
            self.keyboard.type_text('passwd\n')
            self.stage = 20
        elif self.stage == 13 and '\nvt-one-ready\n' in observed and has_shell_prompt(observed):
            self.after = len(text)
            self.keyboard.key('alt-f2')
            self.stage = 14
        elif self.stage == 14:
            if self.advance(text, ' login: ', 'root' if self.vt == 3 else 'tester'):
                self.stage = 15
        elif self.stage == 15:
            if self.advance(text, 'Password: ', 'fixture-root-phrase' if self.vt == 3 else self.password):
                self.stage = 16
        elif self.stage == 16 and has_shell_prompt(observed):
            self.after = len(text)
            label = f'VT{self.vt + 1} alive'
            self.keyboard.type_text("printf '\\033[2J\\033[3;4H" + label + "\\n'; ps -p $$ -o tty=; who; echo marker:${VT_MARK:-empty}\n")
            self.stage = 17
        elif self.stage == 17 and has_shell_prompt(observed):
            if not any(line.strip() == f'tty{self.vt}' for line in observed.splitlines()) or '\nmarker:empty\n' not in observed:
                raise RuntimeError('VT routing or shell isolation failed: ' + observed)
            if sum('pid=' in line for line in observed.splitlines()) != self.vt + 1:
                raise RuntimeError('simultaneous VT roster mismatch: ' + observed)
            verify_display(self.qmp, self.serial, f'VT{self.vt + 1} alive', uefi=self.uefi,
                           attributes=[7] * len(f'VT{self.vt + 1} alive'))
            self.after = len(text)
            if self.vt < 3:
                self.vt += 1
                self.keyboard.key(f'alt-f{self.vt + 1}')
                self.stage = 14
            else:
                self.roster = sorted(line.strip() for line in observed.splitlines() if 'pid=' in line)
                self.keyboard.type_text('ps -e -o pid,comm\n')
                self.stage = 32
        elif self.stage == 32 and has_shell_prompt(observed):
            providers = re.findall(r'^\s*(\d+)\s+(?:\S*/)?user-srv\s*$', observed, re.M)
            if len(providers) != 1:
                raise RuntimeError('expected one live account provider: ' + observed)
            self.after = len(text)
            self.keyboard.type_text('kill -9 ' + providers[0] + '\n')
            self.stage = 33
        elif self.stage == 33 and 'init: signed account service ready' in observed:
            self.after = len(text)
            self.restore_until = time.monotonic() + 10
            self.keyboard.type_text('who\n')
            self.stage = 34
        elif self.stage == 34 and has_shell_prompt(observed):
            restored = sorted(line.strip() for line in observed.splitlines() if 'pid=' in line)
            if restored != self.roster and time.monotonic() < self.restore_until:
                self.after = len(text)
                self.keyboard.type_text('who\n')
                return
            if restored != self.roster:
                raise RuntimeError('restored roster differs from admitted sessions: ' + observed)
            self.after = len(text)
            self.keyboard.key('alt-f1')
            self.keyboard.type_text('echo first:$VT_MARK; ps -p $$ -o tty=\n')
            self.stage = 18
        elif self.stage == 18 and has_shell_prompt(observed):
            if '\nfirst:first\n' not in observed or not any(line.strip() == 'tty0' for line in observed.splitlines()):
                raise RuntimeError('original VT shell state was not retained: ' + observed)
            self.after = len(text)
            self.keyboard.key('alt-left')
            self.stage = 35
        elif self.stage == 35:
            self.advance(text, ' login: ', 'tester')
        elif self.stage == 36:
            self.advance(text, 'Password: ', self.password)
        elif self.stage == 37 and has_shell_prompt(observed):
            self.after = len(text)
            command = r"printf '\033[2J\033[3;4HVTHI alive\n'; ps -p $$ -o tty=; who"
            self.keyboard.type_text(command + '\n')
            self.stage = 38
        elif self.stage == 38 and has_shell_prompt(observed):
            roster = [line for line in observed.splitlines() if 'pid=' in line]
            if not any(line.strip() == 'tty62' for line in observed.splitlines()) or len(roster) != 5:
                raise RuntimeError('highest VT routing or roster mismatch: ' + observed)
            verify_display(self.qmp, self.serial, 'VTHI alive', uefi=self.uefi, attributes=[7] * 10)
            self.after = len(text)
            self.keyboard.key('alt-right')
            self.keyboard.type_text('echo wrapped:$VT_MARK; ps -p $$ -o tty=\n')
            self.stage = 39
        elif self.stage == 39 and has_shell_prompt(observed):
            if '\nwrapped:first\n' not in observed or not any(
                    line.strip() == 'tty0' for line in observed.splitlines()):
                raise RuntimeError('VT focus did not wrap back to the original session: ' + observed)
            if any(secret in text for secret in ('gui-fixture-phrase', 'changed-fixture-phrase',
                                                'wrong-fixture-phrase', 'fixture-root-phrase', 'sensitive-fragment')):
                raise RuntimeError('password was echoed during VT login')
            self.done = True

    def report(self):
        return dict(provisioned=True, uid=1000, wrong_password_rejected=True,
                    shadow_denied=True, logout_respawn=True, persistent_relogin=True,
                    password_echo=False, own_password_change=True, nonroot_account_admin=True, interrupted_echo_restored=True, simultaneous_vts=5, highest_vt=62, trusted_keyboard_switch=True, screens_verified=True,
                    admin_reset_locked_root=True, four_sessions_restored=True)
