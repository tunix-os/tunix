"""Exercise the installed userland through PS/2 reports and terminal-srv."""
import time
from terminal_fixture import Keyboard, verify_display
from smoke import SGR


def exercise(qmp, serial, *, uefi=False):
    """Verify disk-default zsh, real terminal libraries and foreground jobs."""
    keyboard = Keyboard(qmp)
    key, type_text = keyboard.key, keyboard.type_text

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
    verify_display(qmp, serial, 'Wave4 curses: press Right then q', uefi=uefi)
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
