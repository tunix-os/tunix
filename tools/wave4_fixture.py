"""Exercise the installed userland through PS/2 reports and terminal-srv."""
import time
import json
import re
from pathlib import Path
from iommu_test import qmp_commands
from smoke import SGR


def exercise(qmp, serial, *, uefi=False):
    """Verify disk-default zsh, real terminal libraries and foreground jobs."""
    punctuation = {
        ' ': 'spc', '\n': 'ret', '\t': 'tab', '-': 'minus', '=': 'equal',
        '[': 'bracket_left', ']': 'bracket_right', ';': 'semicolon',
        "'": 'apostrophe', ',': 'comma', '.': 'dot', '/': 'slash',
        '\\': 'backslash', '`': 'grave_accent',
    }
    shifted = dict(zip('!@#$%^&*()_+{}:"<>?|~',
                       ['1', '2', '3', '4', '5', '6', '7', '8', '9', '0',
                        'minus', 'equal', 'bracket_left', 'bracket_right',
                        'semicolon', 'apostrophe', 'comma', 'dot', 'slash',
                        'backslash', 'grave_accent']))

    def key(code):
        qmp_commands(qmp, [('human-monitor-command', {'command-line': 'sendkey ' + code + ' 10'})])
        time.sleep(.025)

    def type_text(value):
        for character in value:
            code = punctuation.get(character, character)
            if character in shifted:
                code = 'shift-' + shifted[character]
            elif character.isupper():
                code = 'shift-' + character.lower()
            key(code)

    def wait(marker, start, prompt=False):
        deadline = time.monotonic() + 90
        while time.monotonic() < deadline:
            text = SGR.sub(b'', serial.read_bytes()[start:]).decode(errors='replace')
            if any(error in text for error in ('Wave4 failure', '[panic]', 'Wave4 child status=')):
                raise RuntimeError('Wave4 fixture failed: ' + text)
            if marker in text and (not prompt or 'tunix$ ' in text):
                return text
            time.sleep(.03)
        raise RuntimeError('Wave4 timeout waiting for ' + marker + ': ' + text)

    def command(value, marker):
        start = serial.stat().st_size
        type_text(value + '\n')
        return wait(marker, start, True)

    def display_check():
        expected = 'Wave4 curses: press Right then q'
        capture = serial.resolve().with_suffix('.screen.ppm' if uefi else '.vga.bin')
        deadline = time.monotonic() + 2
        while time.monotonic() < deadline:
            try:
                if uefi:
                    qmp_commands(qmp, [('screendump', {'filename': str(capture)})])
                    magic, dimensions, maximum, pixels = capture.read_bytes().split(b'\n', 3)
                    width, height = map(int, dimensions.split())
                    assert magic == b'P6' and maximum == b'255' and width >= 640 and height >= 400
                    font = Path(__file__).resolve().parents[1] / 'kernel/drivers/font8x8.hpp'
                    glyphs = []
                    for line in font.read_text().splitlines():
                        values = re.findall(r'0x([0-9A-Fa-f]{2})', line.split('//')[0])
                        if len(values) == 8:
                            glyphs.append([int(value, 16) for value in values])
                    for column, character in enumerate(expected, 3):
                        for y in range(8):
                            for x in range(8):
                                at = ((2 * 16 + y * 2) * width + column * 8 + x) * 3
                                red, green, blue = pixels[at:at + 3]
                                lit = bool(glyphs[ord(character)][y] & (1 << x))
                                assert bool(red or green or blue) == lit
                                if lit:
                                    assert red < 16 and green > 100 and blue > 100
                else:
                    qmp_commands(qmp, [('human-monitor-command', {
                        'command-line': f'pmemsave 0xb8000 4000 "{capture}"'})])
                    data = capture.read_bytes()[(2 * 80 + 3) * 2:][:len(expected) * 2]
                    assert data[::2] == expected.encode() and all(value == 3 for value in data[1::2])
                serial.with_suffix('.display.json').write_text(json.dumps(
                    dict(transport='GOP' if uefi else 'VGA', row=2, column=3,
                         text=expected, color='cyan on black', verified=True), indent=2) + '\n')
                return
            except AssertionError:
                time.sleep(.03) # Serial emission can precede the final row paint.
            finally:
                capture.unlink(missing_ok=True)
        raise RuntimeError('ncurses text/color did not reach the physical display')

    results = [command('print -r -- $ZSH_VERSION', '5.9.2')]
    results.append(command('/usr/bin/wave4-smoke', 'Wave4 native terminal/library/shell suite passed:'))

    start = serial.stat().st_size
    type_text('/usr/bin/wave4-smoke readline\n')
    wait('wave4-readline> ', start)
    type_text('hello wrld')
    for _ in range(3): key('left')
    type_text('o')
    key('end')
    key('ret')
    wait('wave4-history> ', start)
    key('up')
    key('ret')
    results.append(wait('Wave4 Readline editing/history passed', start, True))

    start = serial.stat().st_size
    type_text('/usr/bin/wave4-smoke curses\n')
    wait('Wave4 curses: press Right then q', start)
    display_check()
    key('right')
    key('q')
    results.append(wait('Wave4 curses keyboard/color/restore passed', start, True))

    start = serial.stat().st_size
    type_text('bc -q\n')
    time.sleep(.2)
    type_text('2^64\n')
    wait('18446744073709551616', start)
    type_text('quit\n')
    results.append(wait('tunix$ ', start))

    start = serial.stat().st_size
    type_text('print -r -- edit-ox')
    key('backspace')
    type_text('k\n')
    results.append(wait('\nedit-ok', start, True))
    start = serial.stat().st_size
    key('up')
    key('ret')
    results.append(wait('\nedit-ok', start, True))
    # Completion executes the full fixture again, proving both insertion and
    # the absence of an accidental trailing character in the completed path.
    start = serial.stat().st_size
    type_text('/usr/bin/wave4-smo\t\n')
    results.append(wait('Wave4 native terminal/library/shell suite passed:', start, True))

    start = serial.stat().st_size
    type_text('cat\n')
    time.sleep(.2)
    key('ctrl-z')
    wait('tunix$ ', start)
    jobs = command('jobs', 'cat')
    if not any(state in jobs.lower() for state in ('suspended', 'stopped')):
        raise RuntimeError('zsh did not retain its stopped foreground job: ' + jobs)
    start = serial.stat().st_size
    type_text('fg\n')
    time.sleep(.2)
    key('ctrl-c')
    results.append(wait('tunix$ ', start))
    results.append(command('print -r -- foreground-restored', '\nforeground-restored'))
    start = serial.stat().st_size
    type_text('/usr/bin/wave4-smoke suspend\n')
    wait('wave4-suspend> ', start)
    key('ctrl-z')
    wait('tunix$ ', start)
    start = serial.stat().st_size
    type_text('fg\n')
    # Readline need not repaint its unchanged prompt until the next input.
    wait('continued', start)
    time.sleep(.1)
    type_text('resumed\n')
    results.append(wait('Wave4 Readline suspend/resume passed', start, True))
    print('PASS: Wave4 disk-default zsh, ncurses, Readline, bc, editing/completion and jobs')
    return '\n'.join(results)
