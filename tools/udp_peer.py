# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Independent UDP checksum/echo peer on the isolated N4 fixture links."""
import struct
from internet_peer import checksum


class UdpPeer:
    def __init__(self, port):
        self.guest = bytes.fromhex('5254001234') + bytes([0x56 + port])
        self.mac = bytes.fromhex('020000000002')
        self.local = 0x0a000b02 + port * 256
        self.remote = self.local - 1
        self.datagrams = 0
        self.fragments = {}

    def handles(self, frame):
        kind = frame[12:14]
        offset = 28 if kind == b'\x08\x06' else 26
        return kind in (b'\x08\x06', b'\x08\x00') and frame[offset:offset+4] == struct.pack('!I', self.remote)

    def frame(self, kind, data):
        return (self.guest + self.mac + struct.pack('!H', kind) + data).ljust(60, b'\0')

    def handle(self, frame):
        if frame[6:12] != self.guest:
            raise RuntimeError('UDP peer: source MAC')
        if frame[12:14] == b'\x08\x06':
            a = frame[14:42]
            if a[:8] != bytes.fromhex('0001080006040001') or a[24:28] != struct.pack('!I', self.local):
                raise RuntimeError('UDP peer: ARP routing')
            return [self.frame(0x0806, bytes.fromhex('0001080006040002') + self.mac +
                    struct.pack('!I', self.local) + self.guest + struct.pack('!I', self.remote))]
        ip = frame[14:]
        length = struct.unpack('!H', ip[2:4])[0]
        header = (ip[0] & 15) * 4
        if ip[0] != 0x45 or ip[9] != 17 or length > len(ip) or checksum(ip[:header]) or ip[16:20] != struct.pack('!I', self.local):
            raise RuntimeError('UDP peer: IPv4 framing')
        ident, flags = struct.unpack('!HH', ip[4:8])
        if flags & 0x8000:
            raise RuntimeError('UDP peer: reserved fragment flag')
        data = ip[header:length]
        if flags & 0x3fff:
            offset = (flags & 8191) * 8
            more = bool(flags & 0x2000)
            if not data or offset + len(data) > 65535 - header or (more and len(data) % 8):
                raise RuntimeError('UDP peer: fragment bounds')
            if ident not in self.fragments and len(self.fragments) >= 16:
                raise RuntimeError('UDP peer: fragment limit')
            train = self.fragments.setdefault(ident, {'pieces': {}, 'end': None})
            for start, piece in train['pieces'].items():
                if start < offset + len(data) and offset < start + len(piece):
                    raise RuntimeError('UDP peer: fragment overlap')
            train['pieces'][offset] = data
            if not more:
                if train['end'] is not None:
                    raise RuntimeError('UDP peer: duplicate terminal fragment')
                train['end'] = offset + len(data)
            cursor, pieces = 0, []
            for start, piece in sorted(train['pieces'].items()):
                if start != cursor:
                    return []
                pieces.append(piece); cursor += len(piece)
            if cursor != train['end']:
                return []
            data = b''.join(pieces)
            del self.fragments[ident]
        source, port, size, check = struct.unpack('!HHHH', data[:8])
        pseudo = struct.pack('!IIBBH', self.remote, self.local, 0, 17, size)
        body = data[8:]
        fixture_data = (body in (b'wire', b'third', b'') or
                        len(body) in (2500, 65507) and
                        body == bytes(i % 251 for i in range(len(body))))
        if (port != 9000 or size != len(data) or not check or checksum(pseudo + data) or
                not fixture_data):
            raise RuntimeError('UDP peer: payload/checksum')
        response = struct.pack('!HHHH', port, source, size, 0) + data[8:]
        pseudo = struct.pack('!IIBBH', self.local, self.remote, 0, 17, size)
        response = response[:6] + struct.pack('!H', checksum(pseudo + response) or 65535) + response[8:]
        frames = []
        for offset in range(0, len(response), 1480):
            part = response[offset:offset + 1480]
            flags = offset // 8 | (0x2000 if offset + len(part) < len(response) else 0)
            header = struct.pack('!BBHHHBBHII', 0x45, 0, 20 + len(part),
                                 self.datagrams + 1, flags, 64, 17, 0, self.local, self.remote)
            header = header[:10] + struct.pack('!H', checksum(header)) + header[12:]
            frames.append(self.frame(0x0800, header + part))
        self.datagrams += 1
        return frames[::-1]  # Deliberately deliver the terminal fragment first.
