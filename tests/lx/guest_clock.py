# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Native init steps the disposable VM clock after each acknowledgement."""

import errno
import os
import select
import time

assert os.getuid() == 1001
absolute = os.timerfd_create(time.CLOCK_REALTIME, flags=os.TFD_NONBLOCK)
relative = os.timerfd_create(time.CLOCK_REALTIME, flags=os.TFD_NONBLOCK)
cancel = os.timerfd_create(time.CLOCK_REALTIME, flags=os.TFD_NONBLOCK)
os.timerfd_settime(relative, initial=100)
future = time.time() + 100
os.timerfd_settime(absolute, initial=future, flags=os.TFD_TIMER_ABSTIME)
for forward in (True, False):
    os.timerfd_settime(
        cancel, initial=time.time() + 300, flags=os.TFD_TIMER_ABSTIME | os.TFD_TIMER_CANCEL_ON_SET
    )
    os.write(1, b'!')
    assert select.select([cancel], [], [], 4)[0] == [cancel]
    try:
        os.read(cancel, 8)
    except OSError as error:
        assert error.errno == errno.ECANCELED
    else:
        raise AssertionError('UTC cancellation not delivered')
    if forward:
        assert select.select([absolute], [], [], 4)[0] == [absolute]
        assert os.eventfd_read(absolute) == 1
        os.timerfd_settime(absolute, initial=time.time() + 20, flags=os.TFD_TIMER_ABSTIME)
    else:
        assert os.timerfd_gettime(absolute)[0] > 180
    assert not select.select([cancel, relative, absolute], [], [], 0)[0]
    assert 0 < os.timerfd_gettime(relative)[0] <= 100
for fd in (absolute, relative, cancel):
    os.close(fd)
