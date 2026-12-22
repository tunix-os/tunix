# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise real Wave 7 programs inside Tunix through terminal/input services."""
import re
import time
import json
import subprocess
import tempfile
from pathlib import Path
from terminal_fixture import Keyboard, has_shell_prompt, verify_display

SGR = re.compile(rb'\x1b\[[0-9;]*m')


def exercise(qmp, serial, *, uefi=False):
    keyboard = Keyboard(qmp)

    def wait(marker='', after=0, prompt=False):
        deadline = time.monotonic() + 20
        while time.monotonic() < deadline:
            text = SGR.sub(b'', serial.read_bytes()[after:]).decode(errors='replace')
            if (not marker or marker in text) and (not prompt or has_shell_prompt(text)):
                return text
            time.sleep(.03)
        raise RuntimeError('Wave7 timeout: ' + marker + ': ' + text)

    def command(value, marker):
        start = serial.stat().st_size
        keyboard.type_text(value + '\n')
        return wait(marker, start, True)

    results = [command('/usr/bin/less --version', 'less 710'),
               command("printf 'pipe-passed\\n' | /usr/bin/less -F", 'pipe-passed')]
    start = serial.stat().st_size
    keyboard.type_text("i=1; while [ $i -le 120 ]; do echo $i; i=$((i+1)); done > /tmp/pager-input; /usr/bin/less /tmp/pager-input\n")
    wait('24', start)
    keyboard.type_text('/100\n')
    wait('100', start)
    keyboard.key('q')
    results.append(wait('', start, True))
    start = serial.stat().st_size
    keyboard.type_text("printf '\\033[96mWave7 color\\033[0m\\n' | /usr/bin/less -cR\n")
    wait('Wave7 color', start)
    verify_display(qmp, serial, 'Wave7 color', uefi=uefi, row=0, column=0, attributes=[11] * 11)
    keyboard.key('q')
    results.append(wait('', start, True))
    start = serial.stat().st_size
    keyboard.type_text('/usr/bin/less /tmp/pager-input\n')
    wait('24', start)
    keyboard.key('ctrl-z')
    wait('', start, True)
    keyboard.type_text('fg\n')
    keyboard.key('q')
    results.append(wait('', start, True))
    results.append(command('/usr/bin/wave7-smoke', 'Wave7 portable programs and libraries passed'))
    start = serial.stat().st_size
    keyboard.type_text('/usr/bin/ed -s /home/ed-result\n1p\n')
    wait('edited', start)
    start = serial.stat().st_size
    keyboard.key('ctrl-c')
    wait('?', start)
    keyboard.type_text('1p\nQ\n')
    results.append(wait('edited', start, True))
    start = serial.stat().st_size
    keyboard.type_text('/usr/sbin/cfdisk /home/wave7-disk.img\n')
    wait('Linux filesystem', start)
    keyboard.key('q')
    results.append(wait('', start, True))
    print('PASS: Wave7 less/ed, disk-image tools, cfdisk terminal UI, colors and job control')
    return '\n'.join(results)


def verify(filesystem):
    """Independently inspect guest-written files and GPT, without target tools."""
    edited = subprocess.run(['debugfs', '-R', 'cat /home/ed-result', str(filesystem)],
                            capture_output=True, check=True).stdout
    assert edited == b'edited\nbeta\n', 'ed content did not persist'
    with tempfile.TemporaryDirectory(prefix='wave7-verify-') as temporary:
        disk = Path(temporary) / 'disk.img'
        subprocess.run(['debugfs', '-R', 'dump /home/wave7-disk.img ' + str(disk), str(filesystem)],
                       capture_output=True, check=True)
        table = json.loads(subprocess.check_output(['sfdisk', '--json', str(disk)]))['partitiontable']
        assert table['label'] == 'gpt' and table['sectorsize'] == 512
        assert len(table['partitions']) == 1
        partition = table['partitions'][0]
        assert partition['start'] == 2048 and partition['size'] == 16384
        assert partition['type'].upper() == '0FC63DAF-8483-4772-8E79-3D69D8477DE4'
    print('PASS: guest ed bytes and GPT independently verified after VM shutdown')
