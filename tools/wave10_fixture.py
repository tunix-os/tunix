# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise native housekeeping commands through the disk-root console."""
import re
import time

from smoke import SGR
from terminal_fixture import Keyboard, has_shell_prompt


def exercise(qmp, serial):
    keyboard = Keyboard(qmp)

    def text(start):
        return SGR.sub(b'', serial.read_bytes()[start:]).decode(errors='replace').replace('\r', '')

    def wait(start, predicate):
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            result = text(start)
            if predicate(result):
                return result
            time.sleep(.05)
        raise RuntimeError('Wave 10 console timeout: ' + text(start)[-2000:])

    def command(line):
        start = serial.stat().st_size
        keyboard.type_text(line + '\n')
        return wait(start, has_shell_prompt)

    identity = command('/bin/uname -r')
    version = re.search(r'^0\.0\.1(?:-[0-9a-f]{7,})?$', identity, re.M)
    assert version, identity
    for service in ('terminal-srv', 'input-srv', 'network-srv', 'stream-srv',
                    'user-srv', 'storage-srv', 'compat-srv', 'display-srv'):
        assert f'\n{service} {version[0]}\n' in command(f'/sbin/{service} --version')
    for driver in ('e1000e-drv', 'virtio-net-drv', 'edu-drv', 'rtl8169-drv'):
        assert f'\n{driver} {version[0]}\n' in command(f'/usr/libexec/drivers/{driver} --version')

    named = command('lspci')
    assert 'Intel' in named, named
    numbered = command('lspci -Dnn -s 00:00.0')
    assert re.search(r'^0000:00:00\.0 .+\[8086:[\da-f]{4}\]', numbered, re.M), numbered
    numeric = command('lspci -n -d 8086:')
    assert re.search(r'^00:[\da-f]{2}\.\d [\da-f]{4}: 8086:', numeric, re.M), numeric

    formatted = command('dmesg -HP')
    assert '[0.000000]' in formatted, formatted
    assert re.search(r'\[(?:[A-Z][a-z]{2}\d{2} \d{2}:\d{2}|\+\d+\.\d{6})\]',
                     formatted), formatted
    start = serial.stat().st_size
    keyboard.type_text('dmesg -H\n')
    wait(start, lambda output: '[0.000000]' in output)
    keyboard.key('q')
    wait(start, has_shell_prompt)

    start = serial.stat().st_size
    keyboard.type_text('/usr/bin/htop\n')
    wait(start, lambda output: 'PID' in output and 'F2' in output)
    start = serial.stat().st_size
    keyboard.key('f2')
    wait(start, lambda output: 'Meters' in output and 'Display options' in output)
    start = serial.stat().st_size
    keyboard.key('f10')
    wait(start, lambda output: 'PID' in output)
    start = serial.stat().st_size
    keyboard.key('f10')
    wait(start, has_shell_prompt)
    print('PASS: Wave 10 versions, PCI names, dmesg pager and physical F2/F10')
