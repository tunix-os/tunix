# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Independent bounded RFC wire peer for the isolated two-NIC QEMU fixture.

No TAP, host address or external network access. Frames and checksums are built
independently of Tunix. Every session checks reply bytes, not only serial markers.
"""
import struct


def checksum(data):
    data = data + (b'\0' if len(data) % 2 else b'')
    total = sum(struct.unpack('!' + 'H' * (len(data) // 2), data))
    while total >> 16:
        total = (total & 65535) + (total >> 16)
    return (~total) & 65535


def checked_icmp(data):
    return data[:2] + struct.pack('!H', checksum(data[:2] + b'\0\0' + data[4:])) + data[4:]


class Peer:
    def __init__(self, port):
        self.mac = bytes.fromhex('020000000002')
        self.guest = bytes.fromhex('525400123456' if port == 0 else '525400123457')
        self.local = 0x0a000102 + port * 256
        self.remote = self.local - 1
        self.sessions = 0
        self.completed = 0
        self.events = []
        self.fragments = {}
        self.expected = b''
        self.errors = set()
        self.echo_done = False

    def ethernet(self, kind, data):
        frame = self.guest + self.mac + struct.pack('!H', kind) + data
        return frame.ljust(60, b'\0')

    def ipv4(self, data, protocol=1, ident=42, flags=0, options=b''):
        header = struct.pack('!BBHHHBBHII', 0x45 + len(options)//4, 0,
                             20 + len(options) + len(data), ident, flags, 64, protocol,
                             0, self.local, self.remote) + options
        header = header[:10] + struct.pack('!H', checksum(header)) + header[12:]
        return self.ethernet(0x0800, header + data)

    def handle(self, frame):
        if frame[6:12] != self.guest:
            raise RuntimeError('Internet peer: foreign source MAC')
        kind = frame[12:14]
        responses = []
        if kind == b'\x08\x06':
            a = frame[14:42]
            if a[:8] != bytes.fromhex('0001080006040001') or a[8:14] != self.guest:
                raise RuntimeError('Internet peer: malformed ARP request')
            if struct.unpack('!I', a[14:18])[0] != self.remote or struct.unpack('!I', a[24:28])[0] != self.local:
                raise RuntimeError('Internet peer: ARP crossed interfaces')
            if self.sessions != self.completed:
                raise RuntimeError('Internet peer: unexpected ARP retry during active session')
            self.sessions += 1
            self.fragments = {}; self.errors = set(); self.echo_done = False
            responses.append(self.ethernet(0x0806, bytes.fromhex('0001080006040002') +
                self.mac + struct.pack('!I', self.local) + self.guest + struct.pack('!I', self.remote)))
        elif kind == b'\x08\x00':
            p = frame[14:]
            header = (p[0] & 15) * 4
            total, ident, flags = struct.unpack('!HHH', p[2:8])
            if p[0] >> 4 != 4 or header < 20 or total > len(p) or checksum(p[:header]):
                raise RuntimeError('Internet peer: invalid IPv4 header')
            if p[9] != 1 or struct.unpack('!II', p[12:20]) != (self.remote, self.local):
                raise RuntimeError('Internet peer: wrong route or protocol')
            payload = p[header:total]
            if flags & 0x3fff:
                offset = (flags & 8191) * 8
                if total > 576 or offset in self.fragments:
                    raise RuntimeError('Internet peer: bad PMTU/duplicate output fragment')
                self.fragments[offset] = payload
                if flags & 0x2000 and len(payload) % 8:
                    raise RuntimeError('Internet peer: unaligned fragment')
                combined = b''
                for start, data in sorted(self.fragments.items()):
                    if start != len(combined):
                        break
                    combined += data
                if len(combined) == len(self.expected):
                    if combined != self.expected or checksum(combined):
                        raise RuntimeError('Internet peer: reassembled echo differs')
                    self.echo_done = True
            elif payload[0] == 8:
                if len(payload) != 1000 or checksum(payload) or payload[4:8] != bytes.fromhex('74750001'):
                    raise RuntimeError('Internet peer: bad outgoing echo')
                if payload[8:] != bytes((i*7) & 255 for i in range(8,1000)) or flags != 0x4000:
                    raise RuntimeError('Internet peer: echo data/DF mismatch')
                # Quote a real transmitted DF datagram. A forged quote arrives
                # first and must not consume the valid recent-output record.
                error = bytes([3,4,0,0,0,0]) + struct.pack('!H',576) + p[:header+8]
                forged = bytearray(error); forged[-1] ^= 1
                responses += [self.ipv4(checked_icmp(bytes(forged)),ident=10),
                              self.ipv4(checked_icmp(error),ident=11),
                              self.ipv4(checked_icmp(b'\0'+payload[1:]),ident=12)]
                request = checked_icmp(bytes([8,0,0,0,0x12,0x34,0,7]) +
                                       bytes(i % 251 for i in range(12232)))
                self.expected = checked_icmp(b'\0'+request[1:])
                responses.append(self.ipv4(request[:16], ident=52,
                                           options=bytes([7,7,3,0,0,0,0,0])))
                # Out of order, including the first piece last. The echo
                # and the error quote both exceed the former 8-KiB limit.
                fragment_bytes = 1360
                for protocol, ident, data in ((1, 50, request),
                                              (99, 51, b'abcdefgh' + bytes(9 * fragment_bytes - 8))):
                    for offset in reversed(range(0, len(data), fragment_bytes)):
                        end = offset + fragment_bytes
                        flags = offset // 8 | (0x2000 if end < len(data) else 0)
                        responses.append(self.ipv4(data[offset:end], protocol=protocol,
                                                   ident=ident, flags=flags))
            else:
                if checksum(payload):
                    raise RuntimeError('Internet peer: ICMP checksum')
                if payload[0:2] not in (bytes([3,2]), bytes([12,0])):
                    raise RuntimeError('Internet peer: unexpected ICMP reply/error')
                quote = payload[8:]
                if len(quote) < 28 or checksum(quote[:(quote[0]&15)*4]):
                    raise RuntimeError('Internet peer: invalid error quote')
                expected_id = 51 if payload[0] == 3 else 52
                if struct.unpack('!H',quote[4:6])[0] != expected_id:
                    raise RuntimeError('Internet peer: wrong error correlation')
                if payload[0] == 3 and (quote[20:28] != b'abcdefgh' or
                                        struct.unpack('!H', quote[2:4])[0] != 20 + 9 * 1360):
                    raise RuntimeError('Internet peer: incomplete large-datagram quote')
                self.errors.add(payload[0])
            if self.echo_done and self.errors == {3,12} and self.completed < self.sessions:
                self.completed += 1
        else:
            raise RuntimeError('Internet peer: unexpected EtherType')
        self.events.append({'tx':frame.hex(), 'rx':[f.hex() for f in responses]})
        return responses

    def verify(self, count):
        if self.sessions != count or self.completed != count:
            raise RuntimeError(f'Internet peer: incomplete sessions {self.completed}/{self.sessions}, expected {count}')
