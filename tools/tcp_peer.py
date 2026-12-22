# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Independent TCP peer for the isolated NIC fixture, not a general TCP stack.

The fixture loses the first SYN and two data segments, reports selective ACKs,
then echoes a wrapping stream in reversed order. It validates actual Ethernet,
IPv4 and TCP bytes rather than sharing Tunix encoders or state-machine helpers.
"""
import struct
from internet_peer import checksum


class TcpPeer:
    def __init__(self, port):
        self.guest = bytes.fromhex('525400123456' if port == 0 else '525400123457')
        self.mac = bytes.fromhex('020000000002')
        self.local = 0x0a000b02 + port * 256
        self.remote = self.local - 1
        self.flows = {}
        self.completed = 0
        self.syn_losses = 0
        self.data_losses = 0
        self.payload = bytes(i % 251 for i in range(6000))

    def frame(self, destination, seq, ack, flags, payload=b'', options=b''):
        options += b'\0' * (-len(options) % 4)
        tcp = struct.pack('!HHIIBBHHH', 9001, destination, seq & 0xffffffff,
                          ack & 0xffffffff, (5 + len(options) // 4) << 4, flags, 32768, 0, 0)
        tcp += options + payload
        pseudo = struct.pack('!IIBBH', self.local, self.remote, 0, 6, len(tcp))
        tcp = tcp[:16] + struct.pack('!H', checksum(pseudo + tcp)) + tcp[18:]
        ip = struct.pack('!BBHHHBBHII', 0x45, 0, 20 + len(tcp), 1, 0x4000, 64, 6, 0,
                         self.local, self.remote)
        ip = ip[:10] + struct.pack('!H', checksum(ip)) + ip[12:]
        return (self.guest + self.mac + b'\x08\x00' + ip + tcp).ljust(60, b'\0')

    def handle(self, frame):
        ip = frame[14:]
        length = struct.unpack('!H', ip[2:4])[0]
        if (frame[6:12] != self.guest or ip[0] != 0x45 or ip[9] != 6 or
                length > len(ip) or checksum(ip[:20]) or
                ip[12:20] != struct.pack('!II', self.remote, self.local) or
                struct.unpack('!H', ip[6:8])[0] & 0x3fff):
            raise RuntimeError('TCP peer: IP framing/route')
        tcp = ip[20:length]
        if len(tcp) < 20 or checksum(struct.pack('!IIBBH', self.remote, self.local, 0, 6, len(tcp)) + tcp):
            raise RuntimeError('TCP peer: TCP checksum/header')
        source, target, seq, ack, offset, flags, window, _, urgent = struct.unpack('!HHIIBBHHH', tcp[:20])
        header = (offset >> 4) * 4
        if target != 9001 or header < 20 or header > len(tcp) or urgent or flags & 4:
            raise RuntimeError('TCP peer: tuple/header/unexpected reset')
        data = tcp[header:]
        if flags & 2:
            if flags & (1 | 16) or data:
                raise RuntimeError('TCP peer: unexpected active-open segment')
            key = (source, seq)
            if key not in self.flows:
                if len(self.flows) >= 8:
                    raise RuntimeError('TCP peer: flow bound')
                self.flows[key] = {'base': (seq + 1) & 0xffffffff, 'bytes': {}, 'drops': set(),
                                   'segments': 0, 'echo': False, 'fin': False, 'closed': False}
                self.syn_losses += 1
                return []
            return [self.frame(source, 0xfffffff0, seq + 1, 0x12,
                               options=bytes.fromhex('020404b00402'))]
        candidates = [(key, value) for key, value in self.flows.items() if key[0] == source]
        if len(candidates) != 1 or not flags & 16:
            raise RuntimeError('TCP peer: no unique established flow')
        _, flow = candidates[0]
        start = (seq - flow['base']) & 0xffffffff
        if data:
            if start + len(data) > len(self.payload) or data != self.payload[start:start + len(data)]:
                raise RuntimeError('TCP peer: stream data')
            if start not in flow['drops'] and flow['segments'] in (0, 2):
                flow['drops'].add(start)
                flow['segments'] += 1
                self.data_losses += 1
                return []
            flow['segments'] += 1
            for i, byte in enumerate(data, start):
                flow['bytes'][i] = byte
        cursor = 0
        while cursor in flow['bytes']:
            cursor += 1
        if flags & 1:
            if start != 6000:
                raise RuntimeError('TCP peer: FIN sequence')
            flow['fin'] = True
        cumulative = flow['base'] + cursor + (flow['fin'] and cursor == 6000)
        sacks, current = [], cursor + 1
        while current < 6000:
            if current not in flow['bytes']:
                current += 1
                continue
            first = current
            while current in flow['bytes']:
                current += 1
            sacks.append((flow['base'] + first, flow['base'] + current))
        options = (bytes((5, 2 + 8 * len(sacks[:4]))) +
                   b''.join(struct.pack('!II', a & 0xffffffff, b & 0xffffffff) for a, b in sacks[:4])) if sacks else b''
        replies = []
        if data or flags & 1:
            replies.append(self.frame(source, 0xfffffff1 + (6000 if flow['echo'] else 0), cumulative, 16, options=options))
        if cursor == 6000 and not flow['echo']:
            flow['echo'] = True
            self.completed += 1
            for start in reversed(range(0, 6000, 1200)):
                replies.append(self.frame(source, 0xfffffff1 + start, cumulative, 0x18,
                                          self.payload[start:start + 1200]))
        if flow['echo'] and flow['fin'] and not flow['closed']:
            flow['closed'] = True
            replies.append(self.frame(source, 0xfffffff1 + 6000, cumulative, 0x11))
        return replies

    def verify(self, count):
        if self.completed != count or self.syn_losses != count or self.data_losses != 2 * count:
            raise RuntimeError(f'TCP peer: incomplete loss/reorder evidence {self.completed}/{self.syn_losses}/{self.data_losses}')
        if any(not f['closed'] for f in self.flows.values()):
            raise RuntimeError('TCP peer: incomplete half-close')
