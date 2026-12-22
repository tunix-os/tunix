# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Exercise native Vim through keyboard IRQs and the userspace terminal services."""
import json
import re
import time
from smoke import SGR
from terminal_fixture import Keyboard, verify_display, has_shell_prompt


def exercise(qmp, serial, *, uefi=False):
    keyboard = Keyboard(qmp)
    key, type_text = keyboard.key, keyboard.type_text

    def wait(marker, start):
        deadline = time.monotonic() + 90
        while time.monotonic() < deadline:
            text = SGR.sub(b'', serial.read_bytes()[start:]).decode(errors='replace')
            if any(error in text for error in ('Vim failure', 'Vim child status=', '[panic]')):
                raise RuntimeError('Native Vim fixture failed: ' + text)
            if (has_shell_prompt(text) if marker is None else marker in text):
                return text
            time.sleep(.03)
        raise RuntimeError('Vim timeout waiting for ' + (marker or 'shell prompt') + ': ' + text)

    def command(value, marker):
        start = serial.stat().st_size
        type_text(value + '\n')
        text = wait(marker, start)
        wait(None, start)
        return text

    from cursor_fixture import exercise as exercise_cursor
    exercise_cursor(qmp, serial, keyboard, wait, uefi=uefi)

    results = [command('/usr/bin/vim-smoke', 'Vim batch editing/runtime/undo/libcall passed')]
    start = serial.stat().st_size
    type_text('vim /home/vim-interactive.txt\n')
    wait('[New', start)
    wait('\x1b[2 q', start) # System vimrc requests a steady normal-mode block.
    # Compare Vim's own idea of the viewport with the physical scanout.
    columns, rows = 80, 25
    if uefi:
        from iommu_test import qmp_commands
        capture = serial.resolve().with_suffix('.geometry.ppm')
        try:
            qmp_commands(qmp, [('screendump', {'filename': str(capture)})])
            with capture.open('rb') as image:
                assert image.readline().strip() == b'P6'
                width, height = map(int, image.readline().split())
            columns, rows = width // 8, height // 16
        finally:
            capture.unlink(missing_ok=True)
    start_grid = serial.stat().st_size
    type_text(":echo printf('vim-grid=%dx%d', &columns, &lines)\n")
    wait(f'vim-grid={columns}x{rows}', start_grid)
    # Remove mapping ambiguity; normal Vim still owns escape/arrow decoding.
    type_text(':set nocompatible noshowcmd noruler laststatus=0\n')
    type_text('iHello from native Vim?')
    wait('\x1b[3 q', start) # Insert mode requests the blinking underscore.
    key('backspace')
    type_text('!\nsecond ine')
    key('home')
    for _ in range(7): key('right')
    type_text('l')
    key('end')
    key('esc')
    # Undo/redo real insert-mode input, not a synthetic Vimscript mutation.
    type_text('u')
    key('ctrl-r')
    type_text(':highlight TunixVim cterm=NONE ctermfg=6 ctermbg=Black\n')
    type_text(':match TunixVim /^Hello/\n')
    verify_display(qmp, serial, 'Hello', uefi=uefi, row=0, column=0)
    start = serial.stat().st_size
    key('ctrl-z')
    wait(None, start)
    jobs = command('jobs', 'vim')
    if not any(state in jobs.lower() for state in ('suspended', 'stopped')):
        raise RuntimeError('zsh did not retain the suspended Vim job: ' + jobs)
    start = serial.stat().st_size
    type_text('fg\n')
    time.sleep(.2)
    # A shell escape temporarily restores cooked terminal state and group use.
    type_text(':!printf "Vim-shell-escape-ok\\n"\n')
    wait('\nVim-shell-escape-ok', start)
    time.sleep(.1)
    key('ret')
    time.sleep(.1)
    # A real :terminal owns its PTY and parses child output through libvterm.
    # Keep the edited buffer hidden, then return to it after the shell exits.
    type_text(':let g:tunix_edit = bufnr() | set hidden\n:terminal ++curwin /bin/sh\n')
    time.sleep(.3)
    type_text("printf '\\033[2J\\033[H\\033[36mVim-PTY-keyboard\\033[0m\\n'\n")
    verify_display(qmp, serial, 'Vim-PTY-keyboard', uefi=uefi, row=0, column=0)
    start_pty = serial.stat().st_size
    type_text('cat\n')
    key('ctrl-z')
    type_text('jobs\n')
    wait('TSTP', start_pty)
    # fg/Ctrl-C exercise slave foreground changes while Vim retains its master.
    type_text('fg\n')
    time.sleep(.1)
    key('ctrl-c')
    type_text("printf 'pty-input-ok\\n' > /home/vim-pty-keyboard.txt\n")
    type_text('exit\n')
    time.sleep(.2)
    # Vim leaves Terminal-Job mode when the child exits; no Neovim-style
    # "Process exited" banner is promised. Require a command-mode evaluation
    # whose complete marker was never present in the typed command itself.
    type_text(":execute 'buffer ' . g:tunix_edit | echo 'Vim-PTY-returned-' . 'ok'\n")
    wait('Vim-PTY-returned-ok', start_pty)
    type_text(':source /usr/share/vim-tests/redraw.vim\n')
    time.sleep(.2)
    start_direct = serial.stat().st_size
    type_text(":call libcallnr('/usr/lib/vim-test.so','vim_test_direct',0)\n")
    direct = wait('Vim direct requests=', start_direct)
    time.sleep(.1)
    start = serial.stat().st_size
    type_text(':wq\n')
    results.append(wait(None, start))
    results.append(command('/usr/bin/vim-smoke verify', 'Vim interactive file and terminal restoration passed'))
    joined = '\n'.join(results)
    counters = re.search(r'Vim direct requests=(\d+) completed=(\d+) reads=(\d+) waits=(\d+)', direct)
    if not counters:
        raise RuntimeError('Vim terminal dispatch counters missing')
    match = re.search(r'scripts_ns=(\d+) lines=(\d+) batch_ns=(\d+)', joined)
    if not match:
        raise RuntimeError('native Vim batch timing missing')
    redraw = re.search(r'Vim redraw frames=40 seconds=\s*([0-9.]+)', joined)
    if not redraw:
        raise RuntimeError('native Vim redraw timing missing')
    counts = list(map(int, counters.groups()))
    if counts[0] and (counts[0] != counts[1] or not counts[2]):
        raise RuntimeError('Vim direct terminal I/O did not complete cleanly')
    serial.with_suffix('.vim.json').write_text(json.dumps(dict(
        direct=dict(zip(('requests', 'completed', 'reads', 'waits'), counts)),
        pty=dict(scripted=True, keyboard=True, color=True, shell_job_control=True),
        redraw_frames=40, redraw_seconds=float(redraw[1]),
        scripts_ns=int(match[1]), lines=int(match[2]), batch_ns=int(match[3]),
        keyboard='PS/2 -> input-srv -> terminal-srv', display='GOP' if uefi else 'VGA',
        qualification='functional; unpinned guest timing, not a Linux comparison'), indent=2) + '\n')
    print('PASS: native Vim batch, Vim9, file I/O, undo, modules, keyboard, color, PTYs and jobs')
    return joined
