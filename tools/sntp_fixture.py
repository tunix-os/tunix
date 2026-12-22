# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Host-local NTP replies over the guest's production UDP/NAT path."""
from contextlib import contextmanager
import re
import socket
import struct
import time
from threading import Event, Thread

from httpget_fixture import dns_server, guest_command


@contextmanager
def server(ipv6=False):
    with socket.socket(socket.AF_INET6 if ipv6 else socket.AF_INET, socket.SOCK_DGRAM) as sock:
        sock.bind(('::1' if ipv6 else '127.0.0.1', 0))
        sock.settimeout(.1)
        done = Event()
        errors = []

        def serve():
            while not done.is_set():
                try:
                    request, peer = sock.recvfrom(2048)
                except TimeoutError:
                    continue
                try:
                    assert len(request) == 48 and request[0] & 7 == 3
                    cookie, = struct.unpack_from('!Q', request, 40)
                    assert cookie
                    # 2040-01-01 tests the wrapped NTP seconds field.
                    stamp = ((2208988800 + 2208988800) & 0xffffffff) << 32
                    reply = bytearray(48)
                    reply[:2] = b'\x24\x01'
                    incorrect = stamp + (86400 << 32)
                    struct.pack_into('!QQQ', reply, 24, cookie ^ 1, incorrect, incorrect)
                    sock.sendto(reply, peer)  # Wrong originate cookie.
                    struct.pack_into('!Q', reply, 24, cookie)
                    reply[0] |= 0xc0
                    sock.sendto(reply, peer)  # Server says its clock is unsynchronized.
                    reply[0] &= 0x3f
                    struct.pack_into('!QQQ', reply, 24, cookie, stamp, stamp)
                    sock.sendto(reply, peer)
                except Exception as error:
                    errors.append(error)
                    return

        worker = Thread(target=serve, daemon=True)
        worker.start()
        try:
            yield sock.getsockname()[1]
        finally:
            done.set()
            worker.join(2)
            assert not worker.is_alive() and not errors, errors


def exercise(qmp, serial, ipv4, ipv6):
    def command(line, expected):
        return guest_command(qmp, serial, line, expected)

    command(f'sntp -6 -p {ipv6} fec0::2', '2040-01-01T00:00:00.')
    # Use the real production IPv4 fragment-ID retirement interval. IPv6
    # above needs no such wait and executes on the same delegated NIC.
    routes = command('ip route show', '10.0.2.2')
    match = re.search(r'quiet period: (\d+) ms remaining', routes)
    if match:
        time.sleep(int(match[1]) / 1000 + 1)
    with dns_server(hostname=b'pool.ntp.org') as (dns_port, queries):
        command(f'ip dns set 10.0.2.2:{dns_port}', None)
        command(f'sntp -4 -p {ipv4}', '2040-01-01T00:00:00.')
        assert 1 in queries, 'default pool name did not traverse DNS'
    command('ip dns clear', None)
    # A runit start supplies no host. Verify that the stored preference
    # actually selects the server, independent of DNS and command-line mode.
    command("printf 'format=12\\nserver=10.0.2.2\\n' >/etc/time.conf", None)
    command(f'sntp -4 -sq -p {ipv4} && echo ntp-step-ok', '\nntp-step-ok\r\n')
    command("echo server=bad..name >/etc/time.conf", None)
    command(f'sntp -4 -p {ipv4} || echo rejected-config', '\nrejected-config\r\n')
    command(f'sntp -4 -p {ipv4} 10.0.2.2', '2040-01-01T00:00:00.')
    command('rm /etc/time.conf', None)
    print('PASS: native SNTP default DNS, saved and explicit servers, IPv4/IPv6, '
          'response validation and realtime step')
