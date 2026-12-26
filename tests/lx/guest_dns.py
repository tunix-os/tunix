# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Cached answers are available without a separate Internet socket grant."""

import errno
import socket

addresses = socket.getaddrinfo('example.test.', 80, type=socket.SOCK_STREAM)
assert {a[-1][0] for a in addresses} == {'192.0.2.7', '2001:db8::7'}
for operation in [
    lambda: socket.socket(socket.AF_INET, socket.SOCK_DGRAM),
    lambda: open('/tmp/not-delegated', 'w'),
    lambda: open('/dev/fd/0', 'wb'),
]:
    try:
        operation()
    except OSError as error:
        assert error.errno in (errno.EACCES, errno.EPERM, errno.EROFS), error
    else:
        raise AssertionError('unexpected authority')
print('Linux CPython: DNS-only lookup, no Internet sockets or scratch passed', flush=True)
