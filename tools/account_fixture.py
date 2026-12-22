# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Account switching through a real foreground login, keyboard and PTYs."""
import re
import subprocess
import time

from login_fixture import LoginFixture
from terminal_fixture import has_shell_prompt


def verify_audit(image):
    """The shell fixture has syncfs'd its root. Check the persisted format and privacy."""
    def inspect(command):
        return subprocess.run(['debugfs', '-R', command + ' /var/log/account.log', str(image)],
                              check=True, capture_output=True).stdout

    stat = inspect('stat')
    if not re.search(rb'Type:\s+regular\s+Mode:\s+0600\b', stat) or not re.search(rb'User:\s+0\b', stat):
        raise RuntimeError('account log is missing or not private to root')
    # Whitelist the whole record, including failed requests. Never print a
    # malformed line that might contain password material or command text.
    schema = re.compile(
        rb'time=-?\d+ action=(su|sudo|list|forget|forget-all|validate) login=\d+ uid=\d+ '
        rb'session=\d+ tty=\d+ process=\d+ command=\d+:\d+ target=\d+ request=\d+ '
        rb'revision=\d+ admission=(\d+)')
    decisions = set()
    for number, line in enumerate(inspect('cat').splitlines(), 1):
        match = schema.fullmatch(line)
        if not match:
            raise RuntimeError(f'unexpected account audit fields in record {number}')
        decisions.add((match[1], int(match[2]) == 0))
    if not {(b'su', True), (b'su', False), (b'sudo', True), (b'list', False)} <= decisions:
        raise RuntimeError('missing account admission or rejection record')
    print('PASS: private account audit contains only numeric fields and known actions')


class AccountFixture(LoginFixture):
    def steps(self):
        yield 'sudo -n /bin/sh -c true; echo cold:$?', 'cold:1'
        yield 'sudo -l', 'Machine administrator: any command as any local account.'
        yield 'sudo -v', '[sudo] Your password: ', 'prompt'
        yield 'interrupt-fragment', '', 'interrupt'
        yield 'sudo -nv; echo interrupted:$?', 'interrupted:1'
        yield 'sudo -v', '[sudo] Your password: ', 'prompt'
        yield self.password, ''
        yield 'account-probe', 'account probe passed'
        yield 'sudo -n account-probe immutable; echo monitor:$?', 'monitor:42'
        yield 'sudo -n account-probe aliases', 'secure aliases passed'
        yield "sudo -n -u tester /bin/sh -c 'sudo -nv; echo other-tty:$?'", 'other-tty:1'
        yield "sudo -ns -- /bin/sh -c 'echo argv:$1' sh 'literal $USER'", 'argv:literal $USER'
        yield "sudo -n /bin/sh -c 'echo via-pty:$USER; ps -p $$ -o uid=; exit 37'; echo exit:$?", 'via-pty:root\n0\nexit:37'
        yield "echo pipeline | sudo -n /bin/sh -c 'cat; echo via-pipe:$USER' | cat", 'pipeline\nvia-pipe:root'
        yield "sudo -n -i", '', 'nested'
        yield 'echo nested:$USER:$HOME; pwd', 'nested:root:/root\n/root', 'nested'
        yield 'exit', ''
        yield "sudo -n /bin/sh -c 'echo pty-ready; exec /bin/cat'", 'pty-ready', 'marker'
        yield 'ctrl-z', '', 'key'
        yield 'jobs', 'STOP'
        yield 'fg', '', 'resume'
        yield 'ctrl-c', '', 'key'
        yield 'echo after-signals', 'after-signals'
        yield "printf '#!/bin/sh\\necho script:$USER:$1\\n' > ./run; chmod 700 run; sudo -n ./run 'two words'", 'script:root:two words'
        yield 'sudo -k; sudo -nv; echo forget:$?', 'forget:1'
        yield "su - tester -c 'echo switch:$USER:$HOME'", 'Password: ', 'prompt'
        yield self.password, 'switch:tester:/home/tester'
        yield 'sudo -nv; echo separate:$?', 'separate:1'
        yield "echo stream | sudo cat; echo read:$?", '[sudo] Your password: ', 'prompt'
        yield self.password, 'stream\nread:0'
        yield 'account-probe edit', 'pending approval revoked'
        yield 'sudo -nv; echo changed:$?', 'changed:1'
        yield "sudo -u other /bin/sh -c 'echo user:$USER; sudo -nl; echo admin:$?'", '[sudo] Your password: ', 'prompt'
        yield self.password, 'admin:1'
        # Exercise a real credential vector larger than the wire's inline
        # group prefix. Stay in one authorized command across all the edits.
        yield ("sudo -n sh -ec 'groupadd stafftest; groupadd -f stafftest; "
               "useradd -MG stafftest timothy; usermod -aG admin timothy; "
               "grep -q ^stafftest:.*timothy /etc/group; grep -q ^admin:.*timothy /etc/group; "
               "if usermod -l badrename -G stafftest,missing timothy; then exit 1; fi; "
               "grep -q ^admin:.*timothy /etc/group; usermod --groups=stafftest timothy; "
               "if grep -q ^admin:.*timothy /etc/group; then exit 1; fi; "
               'usermod -G "" timothy; if grep -q ^stafftest:.*timothy /etc/group; then exit 1; fi; '
               "i=0; while [ $i -lt 16 ]; do groupadd extra$i; i=$((i+1)); done; "
               "usermod -G extra0,stafftest other; usermod -rG stafftest other; "
               "usermod --append --groups " + ','.join(f'extra{i}' for i in range(1, 16)) +
               " other; exec passwd other'",
               'New password: ', 'prompt')
        yield 'other-fixture-phrase', 'Retype password: ', 'prompt'
        yield 'other-fixture-phrase', 'Password updated.'
        yield "su - other -c 'account-probe groups && echo target:$USER:$HOME'", 'Password: ', 'prompt'
        yield 'other-fixture-phrase', 'extended groups passed\ntarget:other:/home/other'
        yield "su other -c 'echo denied'; echo wrong:$?", 'Password: ', 'prompt'
        yield self.password, 'wrong:1'
        yield "su root -c 'echo denied'; echo locked:$?", 'Password: ', 'prompt'
        yield self.password, 'locked:1'
        yield 'sudo -v', '[sudo] Your password: ', 'prompt'
        yield self.password, ''
        yield 'sudo -K; sudo -nv; echo purged:$?', 'purged:1'
        yield 'sudo -v', '[sudo] Your password: ', 'prompt'
        yield self.password, ''
        yield "sudo -n /bin/sh -c 'grep -q action=su /var/log/account.log && echo audit-ok'", 'audit-ok', 'line'
        # Select a new startup policy on this disposable guest. A fresh
        # provider must honor it even after a successful password check.
        yield ("sudo -n sh -c 'echo sudo_timeout_ms=0 > /etc/user-srv.conf && echo configured'",
               'configured', 'line')
        yield 'account-probe restart', 'pending approval revoked', 'restart'
        yield 'sudo -nv; echo replaced:$?', 'replaced:1'
        yield "sudo sh -c 'echo confirmed:$USER'", '[sudo] Your password: ', 'prompt'
        yield self.password, 'confirmed:root'
        yield 'sudo -nv; echo uncached:$?', 'uncached:1'
        yield 'sudo -K; ps -p $$ -o uid=', '1000'

    def tick(self, text):
        if self.done:
            return
        if self.stage < 7:
            return super().tick(text)
        observed = text[self.after:].replace('\r', '')
        if self.stage == 7:
            if not has_shell_prompt(observed):
                return
            self.tests = iter(self.steps())
        else:
            wait = self.wait
            prompt = has_shell_prompt(observed)
            if wait == 'nested':
                prompt = prompt or re.search(r'(?:^|\n)[^\n]*[#$] $', observed)
            if wait == 'prompt' and self.expected in observed:
                prompt = True
            elif wait == 'marker':
                prompt = self.expected in observed.splitlines()
            elif wait == 'restart':
                prompt = 'init: signed account service ready' in observed and prompt
            elif wait == 'resume':
                prompt = observed.count('resumed-data') >= 2
            elif wait == 'line':
                prompt = prompt and self.expected in observed.splitlines()
            if not prompt and time.monotonic() < self.until:
                return
            lines = '\n'.join(s.strip() for s in observed.splitlines())
            if not prompt or self.expected.strip() not in lines:
                raise RuntimeError(f'Account step {self.stage - 7} expected {self.expected!r}, got {observed!r}')
            if any(secret in text for secret in (self.password, 'other-fixture-phrase', 'interrupt-fragment')):
                raise RuntimeError('Account password was echoed')
        test = next(self.tests, None)
        if not test:
            self.done = True
            return
        self.after = len(text)
        self.stage += 1
        self.expected = test[1]
        self.wait = test[2] if len(test) > 2 else 'shell'
        if self.wait == 'interrupt':
            self.keyboard.type_text(test[0])
            self.keyboard.key('ctrl-c')
        elif self.wait == 'key':
            self.keyboard.key(test[0])
        elif self.wait == 'resume':
            self.keyboard.type_text('fg\n')
            time.sleep(.2)
            self.keyboard.type_text('resumed-data\n')
        else:
            self.keyboard.type_text(test[0] + '\n')
        self.until = time.monotonic() + 10

    def report(self):
        return dict(steps=self.stage - 7, password_echo=False, login_uid=1000)
