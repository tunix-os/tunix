# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Multiqueue NIC fixture inside an explicit fresh `unshare -Urn` namespace.

No host link, route or firewall is changed. QEMU receives real multiqueue TAP
FDs, not single-queue socket backends labelled mq=on. A packet socket preserves
nic_test's independently checked Ethernet peer while the kernel selects queues.
"""
import fcntl
import os
import socket
import struct
import subprocess
from pathlib import Path


class Queues:
    def __init__(self, name, count):
        self.fds = []
        try:
            for _ in range(count):
                fd = os.open('/dev/net/tun', os.O_RDWR | os.O_NONBLOCK)
                self.fds.append(fd)
                # IFF_TAP | IFF_NO_PI | IFF_MULTI_QUEUE. No vnet header or offload.
                fcntl.ioctl(fd, 0x400454ca, struct.pack('16sH', name.encode(), 0x1102))
        except BaseException:
            self.close()
            raise

    def fileno(self):
        return self.fds[0]

    def close(self):
        for fd in self.fds:
            os.close(fd)
        self.fds = []


class Peer:
    def __init__(self, name, count):
        self.name = name
        self.count = count
        self.socket = socket.socket(socket.AF_PACKET, socket.SOCK_RAW, socket.htons(3))
        self.socket.setsockopt(263, 23, 1)  # SOL_PACKET / PACKET_IGNORE_OUTGOING.
        self.socket.bind((name, 0))

    def fileno(self):
        return self.socket.fileno()

    def recv(self, size):
        frame = self.socket.recv(size - 4)
        # Ethernet minimum padding is a wire property; TAP need not supply it.
        frame = frame.ljust(60, b'\0')
        return struct.pack('!I', len(frame)) + frame

    def sendall(self, encoded):
        size = struct.unpack('!I', encoded[:4])[0]
        frame = encoded[4:]
        group = frame[14] if len(frame) >= 15 and frame[12:14] == b'\x88\xb8' else 0
        if group >= self.count:
            raise RuntimeError('TAP peer: invalid queue qualification group')
        # The scripted regression intentionally keeps legacy fixtures on group
        # zero. Dedicated per-group packets exercise each real RX queue; normal
        # performance fixtures must use the kernel's natural flow selection.
        self.socket.setsockopt(socket.SOL_SOCKET, socket.SO_MARK, group + 1)
        if size != len(frame) or self.socket.send(frame) != size:
            raise RuntimeError('TAP peer: partial or malformed Ethernet publication')

    def close(self):
        self.socket.close()
        if self.name in {name for _, name in socket.if_nameindex()}:
            subprocess.run(['ip', 'link', 'delete', self.name], check=True, capture_output=True)


def create(port, count):
    interfaces = {name for _, name in socket.if_nameindex()}
    mapping = Path('/proc/self/uid_map').read_text().split()
    # In unshare -Urn, namespace root maps to one non-root host UID. Reading
    # PID 1's namespace symlink is commonly prohibited by ptrace restrictions.
    mapped_root = len(mapping) == 3 and mapping[0] == '0' and mapping[1] != '0' and mapping[2] == '1'
    if not mapped_root or interfaces - {'lo', 'tunixnic0', 'tunixnic1'}:
        raise RuntimeError('multiqueue fixture requires a fresh unshare -Urn namespace')
    name = f'tunixnic{port}'
    queues = Queues(name, count)
    try:
        # Avoid a Linux IPv6/ARP peer interfering with the scripted peer. These
        # links receive no addresses; all replies are crafted by the test.
        Path(f'/proc/sys/net/ipv6/conf/{name}/disable_ipv6').write_text('1\n')
        subprocess.run(['ip', 'link', 'set', name, 'address', '02:00:00:00:00:02'],
                       check=True, capture_output=True)
        subprocess.run(['ip', 'link', 'set', name, 'up'], check=True, capture_output=True)
        subprocess.run(['tc', 'qdisc', 'add', 'dev', name, 'clsact'], check=True, capture_output=True)
        for group in range(count):
            subprocess.run(['tc', 'filter', 'add', 'dev', name, 'egress', 'protocol', 'all',
                            'pref', str(group + 1), 'handle', str(group + 1), 'fw',
                            'action', 'skbedit', 'queue_mapping', str(group)],
                           check=True, capture_output=True)
        return Peer(name, count), queues
    except BaseException:
        queues.close()
        raise
