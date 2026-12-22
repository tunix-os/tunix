# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Independent IPv6 link-local ND/UDP peer for protected NIC fixtures.

No production encoder is shared. Multicast controls are checksum/hop checked;
DAD probes receive no conflicting response. UDP echoes exercise real NIC DMA.
"""
import ipaddress
import struct
from internet_peer import checksum
from tcp_peer import TcpPeer


def address(text):
    return ipaddress.IPv6Address(text).packed


def pseudo(source, destination, protocol, payload):
    return source + destination + struct.pack('!I3xB', len(payload), protocol) + payload


class IPv6Peer:
    def __init__(self, port, dhcp_bindings=1):
        self.guest = bytes.fromhex('525400123456' if port == 0 else '525400123457')
        self.mac = bytes.fromhex('020000000002')
        self.local = address('fe80::2')
        self.prefix = address(f'fd42:{port + 1}::')
        self.server = address(f'fd42:{port + 1}::2')
        self.lease = address(f'fd42:{port + 1}::100')
        self.bindings = [address(f'fd42:{port + 1}::{0x100 + i:x}') for i in range(dhcp_bindings)]
        self.probed = set()
        self.requested_bindings = 0
        self.duid = bytes.fromhex('00030001020000000002')
        self.dhcp = 0
        self.dns = 0
        self.dns_questions = set()
        self.fragments = {}
        self.tcp = TcpPeer(port)
        self.tcp_sources = {}
        self.mtu_changes = 0
        self.datagrams = self.dad = self.solicitations = self.reports = 0

    def packet(self, destination, protocol, payload, hop=64, source=None):
        header = struct.pack('!IHBB16s16s', 6 << 28, len(payload), protocol, hop,
                             source or self.local, destination)
        mac = b'\x33\x33' + destination[-4:] if destination[0] == 255 else self.guest
        return (mac + self.mac + b'\x86\xdd' + header + payload).ljust(60, b'\0')

    def icmp(self, destination, payload):
        payload = payload[:2] + struct.pack('!H', checksum(pseudo(self.local, destination, 58, payload))) + payload[4:]
        return self.packet(destination, 58, payload, 255)

    def handle(self, frame):
        if frame[6:12] != self.guest or frame[12:14] != b'\x86\xdd':
            raise RuntimeError('IPv6 peer: Ethernet identity')
        packet = frame[14:]
        if len(packet) < 40 or packet[0] >> 4 != 6:
            raise RuntimeError('IPv6 peer: base header')
        length, protocol, hop = struct.unpack('!HBB', packet[4:8])
        source, destination = packet[8:24], packet[24:40]
        if length > len(packet) - 40:
            raise RuntimeError('IPv6 peer: truncated payload')
        payload = packet[40:40 + length]
        router_alert = False
        if protocol == 0:
            if len(payload) < 8 or payload[:8] != bytes([58, 0, 5, 2, 0, 0, 1, 0]):
                raise RuntimeError('IPv6 peer: MLD Router Alert')
            protocol, payload, router_alert = 58, payload[8:], True
        if protocol == 44:
            if len(payload) < 8:
                raise RuntimeError('IPv6 peer: fragment header')
            next_header, reserved, flags, identity = struct.unpack('!BBHI', payload[:8])
            offset, more = flags & 0xfff8, flags & 1
            if reserved or flags & 6 or not payload[8:] or (more and len(payload[8:]) % 8):
                raise RuntimeError('IPv6 peer: fragment bounds')
            key = (source, destination, identity)
            train = self.fragments.setdefault(key, {'parts': {}, 'end': None, 'next': next_header})
            if train['next'] != next_header:
                raise RuntimeError('IPv6 peer: fragment Next Header mismatch')
            for start, data in train['parts'].items():
                if start < offset + len(payload) - 8 and offset < start + len(data):
                    raise RuntimeError('IPv6 peer: fragment overlap')
            train['parts'][offset] = payload[8:]
            if not more:
                train['end'] = offset + len(payload) - 8
            joined = b''
            for start, data in sorted(train['parts'].items()):
                if start != len(joined):
                    return []
                joined += data
            if len(joined) != train['end']:
                return []
            del self.fragments[key]
            protocol, payload = next_header, joined
        if checksum(pseudo(source, destination, protocol, payload)):
            raise RuntimeError('IPv6 peer: upper-layer checksum')
        if protocol == 58:
            kind = payload[0]
            if kind in (131, 132, 143):
                if hop != 1 or not router_alert:
                    raise RuntimeError('IPv6 peer: MLD scope')
                self.reports += 1
                return []
            if hop != 255:
                raise RuntimeError('IPv6 peer: ND hop limit')
            if kind == 133:
                self.solicitations += 1
                pio = bytes([3, 4, 64, 0xc0]) + struct.pack('!III', 3600, 1800, 0) + self.prefix
                ra = bytes([134, 0, 0, 0, 64, 0xc0]) + struct.pack('!HII', 600, 30000, 1000)
                servers = [self.server, *(address(f'fd42:ffff::{i:x}') for i in range(1, 12))]
                rdnss = bytes([25, 1 + 2 * len(servers), 0, 0]) + struct.pack('!I', 120) + b''.join(servers)
                dnssl = bytes([31, 3, 0, 0]) + struct.pack('!I', 120) + b'\x06router\x07invalid\0'
                return [self.icmp(source, ra + bytes([1, 1]) + self.mac + pio + rdnss + dnssl)]
            if kind == 135 and len(payload) >= 24:
                target = payload[8:24]
                if source == bytes(16):
                    if len(payload) != 24 or destination != address('ff02::1:ff00:0')[:13] + target[-3:]:
                        raise RuntimeError('IPv6 peer: DAD probe')
                    self.dad += 1
                    self.probed.add(target)
                    return []
                if target in (self.local, self.server):
                    na = bytes([136, 0, 0, 0, 0x60, 0, 0, 0]) + target + bytes([2, 1]) + self.mac
                    return [self.icmp(source, na)]
            return []
        if protocol == 6:
            # Reuse the independent loss/reorder scenario with a separate flow
            # ledger. Only the test adapter translates pseudoheaders; Tunix sees
            # exclusively IPv6 packets and checksums throughout this exchange.
            source_port, destination_port = struct.unpack('!HH', payload[:4])
            self.tcp_sources[(source_port, destination_port)] = source
            segment = payload[:16] + b'\0\0' + payload[18:]
            v4pseudo = struct.pack('!IIBBH', self.tcp.remote, self.tcp.local, 0, 6, len(segment))
            segment = segment[:16] + struct.pack('!H', checksum(v4pseudo + segment)) + segment[18:]
            header = struct.pack('!BBHHHBBHII', 0x45, 0, 20 + len(segment), 1, 0x4000, 64, 6, 0,
                                 self.tcp.remote, self.tcp.local)
            header = header[:10] + struct.pack('!H', checksum(header)) + header[12:]
            replies = self.tcp.handle(frame[:12] + b'\x08\x00' + header + segment)
            result = []
            if payload[13] & 2:
                # Shrink after SYN admission, so the established connection must
                # learn a local EMSGSIZE and retransmit at the new segment size.
                ra = bytes([134, 0, 0, 0, 64, 0xc0]) + struct.pack('!HII', 600, 30000, 1000)
                result.append(self.icmp(source, ra + bytes([5, 1, 0, 0]) + struct.pack('!I', 1280)))
                self.mtu_changes += 1
            for reply in replies:
                ipv4 = reply[14:]
                length = struct.unpack('!H', ipv4[2:4])[0]
                data = ipv4[20:length]
                server_port, client_port = struct.unpack('!HH', data[:4])
                client = self.tcp_sources[(client_port, server_port)]
                data = data[:16] + b'\0\0' + data[18:]
                data = data[:16] + struct.pack('!H', checksum(pseudo(self.server, client, 6, data))) + data[18:]
                result.append(self.packet(client, 6, data, source=self.server))
            return result
        if protocol == 17:
            source_port, port, length, check = struct.unpack('!HHHH', payload[:8])
            if port == 547:
                return self.dhcp_reply(source, payload[8:])
            if port == 53:
                return self.dns_reply(source, source_port, payload[8:])
            if port == 9003:
                quote = packet[:40 + struct.unpack('!H', packet[4:6])[0]]
                return [self.icmp(source, struct.pack('!BBHI', 1, 4, 0, 0) + quote)]
            body = payload[8:]
            fixture_data = (body == b'wire6' or len(body) in (2500, 65527) and
                            body == bytes(i % 251 for i in range(len(body))))
            if (destination not in (self.local, self.server) or port != 9000 or
                    not check or length != len(payload) or not fixture_data):
                raise RuntimeError('IPv6 peer: UDP payload/identity')
            response = struct.pack('!HHHH', port, source_port, length, 0) + payload[8:]
            value = checksum(pseudo(destination, source, 17, response)) or 65535
            response = response[:6] + struct.pack('!H', value) + response[8:]
            self.datagrams += 1
            if len(response) <= 1460:
                return [self.packet(source, 17, response, source=destination)]
            frames = []
            for offset in range(0, len(response), 1448):
                part = response[offset:offset + 1448]
                more = offset + len(part) < len(response)
                header = struct.pack('!BBHI', 17, 0, offset | int(more), 400 + self.datagrams)
                frames.append(self.packet(source, 44, header + part, source=destination))
            return frames[::-1]
        raise RuntimeError('IPv6 peer: unsupported protocol')

    def dhcp_reply(self, source, message):
        options = {}
        at = 4
        while at < len(message):
            if len(message) - at < 4:
                raise RuntimeError('DHCPv6 peer: truncated option')
            kind, length = struct.unpack('!HH', message[at:at + 4])
            at += 4
            if length > len(message) - at or kind in options:
                raise RuntimeError('DHCPv6 peer: invalid option')
            options[kind] = message[at:at + length]
            at += length
        kind = message[0]
        if kind not in (1, 3, 5, 6, 8, 9, 11) or 1 not in options:
            raise RuntimeError('DHCPv6 peer: client message')
        if kind in (3, 5, 8, 9) and options.get(2) != self.duid:
            raise RuntimeError('DHCPv6 peer: selected server')
        if kind in (1, 6, 11) and 2 in options:
            raise RuntimeError('DHCPv6 peer: unexpected server selection')
        def option(kind, value):
            return struct.pack('!HH', kind, len(value)) + value
        reply = bytes([2 if kind == 1 else 7]) + message[1:4]
        reply += option(1, options[1]) + option(2, self.duid)
        if kind == 1:
            reply += option(7, b'\xff')
        if kind != 11:
            if len(options.get(3, b'')) < 12:
                raise RuntimeError('DHCPv6 peer: missing IA_NA')
            if kind in (3, 5):
                tail = options[3][12:]
                if len(tail) % 28 or any(tail[i:i+4] != bytes([0, 5, 0, 24])
                                         for i in range(0, len(tail), 28)):
                    raise RuntimeError('DHCPv6 peer: invalid address hints')
                self.requested_bindings = max(self.requested_bindings, len(tail) // 28)
            ia = options[3][:4] + struct.pack('!II', 6, 9)
            ia += b''.join(option(5, binding + struct.pack('!II', 20, 30))
                           for binding in self.bindings)
            reply += option(3, ia)
        servers = self.server + b''.join(address(f'fd42:fffe::{i:x}') for i in range(1, 9))
        domains = b'\x03lab\x07invalid\0' + b''.join(b'\x02x' + bytes([48 + i, 0]) for i in range(8))
        reply += option(23, servers) + option(24, domains)
        udp = struct.pack('!HHHH', 547, 546, 8 + len(reply), 0) + reply
        value = checksum(pseudo(self.local, source, 17, udp)) or 65535
        udp = udp[:6] + struct.pack('!H', value) + udp[8:]
        self.dhcp += 1
        return [self.packet(source, 17, udp)]

    def dns_reply(self, source, port, query):
        at, labels = 12, []
        while at < len(query) and query[at]:
            length = query[at]
            if length > 63 or length >= len(query) - at:
                raise RuntimeError('IPv6 DNS peer: label bounds')
            labels.append(query[at + 1:at + 1 + length])
            at += length + 1
        at += 1
        if at + 4 > len(query):
            raise RuntimeError('IPv6 DNS peer: question extent')
        kind, klass = struct.unpack('!HH', query[at:at + 4])
        at += 4
        name = b'.'.join(labels).lower()
        self.dns_questions.add(name)
        if klass != 1 or kind not in (1, 28):
            raise RuntimeError('IPv6 DNS peer: unsupported question')
        positive = name in (b'lease6.lab.invalid', b'ra6.router.invalid')
        if positive:
            value = self.server if kind == 28 else bytes([192, 0, 2, 6])
            answer = b'\xc0\x0c' + struct.pack('!HHIH', kind, 1, 30, len(value)) + value
            counts, flags = (1, 0), 0x8180
        else:
            zone = b''.join(bytes([len(label)]) + label for label in labels[-2:]) + b'\0'
            soa = b'\x02ns' + zone + b'\x0ahostmaster' + zone + struct.pack('!IIIII', 1, 3600, 600, 86400, 30)
            answer = zone + struct.pack('!HHIH', 6, 1, 30, len(soa)) + soa
            counts, flags = (0, 1), 0x8183
        response = query[:2] + struct.pack('!HHHHH', flags, 1, *counts, 0) + query[12:at] + answer
        udp = struct.pack('!HHHH', 53, port, 8 + len(response), 0) + response
        value = checksum(pseudo(self.server, source, 17, udp)) or 65535
        udp = udp[:6] + struct.pack('!H', value) + udp[8:]
        self.dns += 1
        return [self.packet(source, 17, udp, source=self.server)]
