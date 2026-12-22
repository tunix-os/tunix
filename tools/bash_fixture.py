# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise the installed Bash with real input events and foreground process groups."""
import re
import time

from smoke import SGR
from terminal_fixture import Keyboard, SHELL_PROMPT


def exercise(qmp, serial):
    keyboard = Keyboard(qmp)

    def wait(start, pattern):
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            data = re.sub(rb'\x1b\[\?2004[hl]', b'', serial.read_bytes()[start:])
            output = SGR.sub(b'', data).decode(errors='replace').replace('\r', '')
            if '[panic]' in output or 'Bash fixture failed' in output:
                raise RuntimeError(output)
            if re.search(pattern, output):
                return output
            time.sleep(.04)
        raise RuntimeError(f'Bash keyboard test expected {pattern!r} in {output!r}')

    def command(text, pattern):
        start = serial.stat().st_size
        keyboard.type_text(text + '\n')
        return wait(start, pattern)

    command('/tmp/bash-port.sh', '\nBash script, temporary files, history and loadable builtin passed')
    command('/usr/bin/bash -il', r'root@tunix:[^\n]*\$ ')
    command("PS1='btest> '", '\nbtest> ')
    command('echo history-ok', '\nhistory-ok\nbtest> ')
    start = serial.stat().st_size
    keyboard.key('up')
    keyboard.key('ret')
    wait(start, '\nhistory-ok\nbtest> ')
    start = serial.stat().st_size
    keyboard.type_text('echo edit-okx')
    keyboard.key('backspace')
    keyboard.key('ret')
    wait(start, '\nedit-ok\nbtest> ')
    command('echo /tmp/bash-po\t', '\n/tmp/bash-port.sh ?\nbtest> ')

    start = serial.stat().st_size
    keyboard.type_text('/bin/cat\n')
    time.sleep(.2)
    keyboard.key('ctrl-z')
    wait(start, 'Stopped[^\n]*cat')
    command('jobs', 'Stopped[^\n]*cat')
    start = serial.stat().st_size
    keyboard.type_text('fg\n')
    wait(start, '\n/bin/cat')
    keyboard.key('ctrl-c')
    wait(start, 'btest> ')
    command('echo jobs-ok', '\njobs-ok\nbtest> ')
    # This stopped child has no terminal input, so it can finish under bg.
    command("bash -c 'kill -STOP $$; echo resumed >/tmp/bg-result'", 'Stopped[^\n]*bash')
    command('bg', r'\[\d+\].*bash')
    command('wait; read -r value </tmp/bg-result; echo bg-$value', '\nbg-resumed\nbtest> ')
    output = command('exit', SHELL_PROMPT.pattern)
    print('PASS: packaged Bash editing, completion, history and foreground jobs')
    return output
