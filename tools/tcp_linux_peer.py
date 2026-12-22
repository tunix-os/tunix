# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Real Linux TCP peer in an explicitly created private test network namespace.

Run the NIC test with `unshare -Urn ... --tcp-peer linux`. This creates only
namespace-local TAP links and uses the running, recorded Linux kernel as peer.
No host route, firewall rule, interface or persistent device is changed.
"""
import fcntl
import hashlib
import os
import platform
import select
import socket
import struct
import subprocess
import threading
from pathlib import Path


class LinuxPeer:
    def __init__(self, port):
        # Refuse ordinary host execution: only a fresh namespace with lo may
        # exist before our own test TAPs. Never configure a production interface.
        interfaces = {name for _, name in socket.if_nameindex()}
        if interfaces - {'lo', 'tunixpeer0', 'tunixpeer1'}:
            raise RuntimeError('Linux peer requires a fresh unshare -Urn network namespace')
        self.name = f'tunixpeer{port}'
        self.address = f'10.0.{11 + port}.2'
        self.guest_address = f'10.0.{11 + port}.1'
        self.fd = os.open('/dev/net/tun', os.O_RDWR | os.O_NONBLOCK)
        try:
            fcntl.ioctl(self.fd, 0x400454ca, struct.pack('16sH', self.name.encode(), 0x1002))
            for args in (['link', 'set', self.name, 'address', '02:00:00:00:00:02'],
                         ['address', 'add', self.address + '/24', 'dev', self.name],
                         ['link', 'set', self.name, 'up'],
                         ['neigh', 'replace', self.guest_address, 'lladdr',
                          f'52:54:00:12:34:{0x56 + port:02x}', 'nud', 'permanent', 'dev', self.name]):
                subprocess.run(['ip', *args], check=True, capture_output=True)
            self.listener = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
            self.listener.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            self.listener.bind((self.address, 9001))
            self.listener.listen(8)
            self.listener.settimeout(.1)
            self.address6 = f'fd42:{port + 1}::2'
            self.guest_address6 = f'fd42:{port + 1}::100'
            subprocess.run(['ip', '-6', 'address', 'add', self.address6 + '/64', 'dev', self.name, 'nodad'], check=True, capture_output=True)
            subprocess.run(['ip', '-6', 'neigh', 'replace', self.guest_address6, 'lladdr',
                            f'52:54:00:12:34:{0x56 + port:02x}', 'nud', 'permanent', 'dev', self.name], check=True, capture_output=True)
            self.listener6 = socket.socket(socket.AF_INET6, socket.SOCK_STREAM)
            self.listener6.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
            self.listener6.setsockopt(socket.IPPROTO_IPV6, socket.IPV6_V6ONLY, 1)
            self.listener6.bind((self.address6, 9001))
            self.listener6.listen(8)
            self.listener6.settimeout(.1)
        except BaseException:
            os.close(self.fd)
            raise
        self.stop = threading.Event()
        self.completed = 0
        self.completed6 = 0
        self.failure = None
        self.thread = threading.Thread(target=self.serve, name=self.name)
        self.thread.start()

    def serve(self):
        try:
            while not self.stop.is_set():
                ready = select.select([self.listener, self.listener6], [], [], .1)[0]
                if not ready:
                    continue
                listener = ready[0]
                ipv6 = listener is self.listener6
                connection, peer = listener.accept()
                with connection:
                    connection.settimeout(15)
                    if peer[0] != (self.guest_address6 if ipv6 else self.guest_address):
                        raise RuntimeError('Linux peer: unexpected source')
                    data = bytearray()
                    while True:
                        block = connection.recv(8192)
                        if not block:
                            break
                        data.extend(block)
                        if len(data) > 6000:
                            raise RuntimeError('Linux peer: stream bound')
                    if data != bytes(i % 251 for i in range(6000)):
                        raise RuntimeError('Linux peer: stream content')
                    connection.sendall(data)
                    connection.shutdown(socket.SHUT_WR)
                    if ipv6: self.completed6 += 1
                    else: self.completed += 1
        except BaseException as error:
            self.failure = repr(error)

    def handle(self, frame):
        if os.write(self.fd, frame) != len(frame):
            raise RuntimeError('Linux peer: partial TAP packet')
        return []

    def pump(self):
        if self.failure:
            raise RuntimeError(self.failure)
        frames = []
        for _ in range(64):
            if not select.select([self.fd], [], [], 0)[0]:
                break
            frame = os.read(self.fd, 65536)
            if (frame[12:14] == b'\x08\x00' and frame[23] == 6) or (frame[12:14] == b'\x86\xdd' and frame[20] == 6):
                frames.append(frame.ljust(60, b'\0'))
        return frames

    def verify(self, count):
        if self.failure or (self.completed != count or self.completed6 != count):
            raise RuntimeError(f'Linux TCP peer: completed={self.completed} expected={count} error={self.failure}')

    def metadata(self):
        notes = Path('/sys/kernel/notes')
        return {'kernel_release': platform.release(), 'kernel_build': platform.version(),
                'kernel_notes_sha256': hashlib.sha256(notes.read_bytes()).hexdigest() if notes.exists() else None,
                'completed': self.completed, 'failure': self.failure,
                'interface': self.name, 'address': self.address}

    def close(self):
        self.stop.set()
        self.thread.join(timeout=16)
        self.listener.close()
        self.listener6.close()
        os.close(self.fd)
        if self.thread.is_alive():
            raise RuntimeError('Linux peer thread failed to retire')
