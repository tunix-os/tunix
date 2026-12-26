# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
import errno
import os
import sys
import termios

assert os.isatty(0) and os.isatty(1)
settings = termios.tcgetattr(0)
modified = settings[:]
modified[3] &= ~termios.ECHO
if sys.argv[1] == 'read':
    try:
        termios.tcsetattr(0, termios.TCSANOW, modified)
    except termios.error as e:
        assert e.args[0] == errno.EPERM
    else:
        raise AssertionError('unexpected PTY control')
else:
    termios.tcsetattr(0, termios.TCSANOW, modified)
    assert not termios.tcgetattr(1)[3] & termios.ECHO
    termios.tcsetwinsize(1, (38, 138))
    assert termios.tcgetwinsize(0) == (38, 138)
    os.write(1, b'Linux PTY')
    termios.tcsetattr(0, termios.TCSANOW, settings)
