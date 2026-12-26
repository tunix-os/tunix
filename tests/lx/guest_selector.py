# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""The native test parent owns a replaceable pathname listener."""

import os
import socket

assert os.environ['DBUS_SESSION_BUS_ADDRESS'] == 'unix:path=/run/bus'
with socket.socket(socket.AF_UNIX) as client:
    client.settimeout(4)
    client.connect('/run/bus')
    assert client.recv(1) == b'!'
for path, failure in (
    ('/run/bus', ConnectionRefusedError),
    ('/lib/lx-work/selector', PermissionError),
    ('/run/other', PermissionError),
):
    with socket.socket(socket.AF_UNIX) as client:
        client.settimeout(2)
        try:
            client.connect(path)
        except failure:
            continue
        raise AssertionError('unexpected connection to ' + path)
print('Linux CPython: delegated socket identity and stale listener passed', flush=True)
