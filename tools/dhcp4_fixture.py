# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Isolated short DHCP lease and DNS peer over QEMU's connected Ethernet FD."""
import contextlib
import socket
import struct
import threading

from internet_peer import checksum

CLIENT = bytes.fromhex('525400123456')
SERVER = bytes.fromhex('020000000002')
BROADCAST = b'\xff' * 6
ADDRESS = 0x0A00020F
PEER = 0x0A000202
DNS_EXTRA = tuple(0xC6336401 + i for i in range(20))


def options(data):
    result = {}
    at = 0
    while at < len(data):
        tag = data[at]
        at += 1
        if tag == 255:
            return result
        if not tag:
            continue
        size = data[at]
        at += 1
        assert tag not in result and at + size <= len(data)
        result[tag] = data[at:at + size]
        at += size
    raise AssertionError('missing DHCP END')


def datagram(mac, ip, src_port, dst_port, data):
    udp = struct.pack('!HHHH', src_port, dst_port, len(data) + 8, 0) + data
    pseudo = struct.pack('!IIBBH', PEER, ip, 0, 17, len(udp))
    udp = udp[:6] + struct.pack('!H', checksum(pseudo + udp) or 65535) + udp[8:]
    header = struct.pack('!BBHHHBBHII', 0x45, 0, 20 + len(udp), 0, 0x4000,
                         64, 17, 0, PEER, ip)
    header = header[:10] + struct.pack('!H', checksum(header)) + header[12:]
    return mac + SERVER + b'\x08\x00' + header + udp


class Peer:
    def __init__(self):
        self.events = []
        self.error = None
        self.offered = False

    def reply(self, kind, xid):
        header = bytearray(240)
        header[:4] = b'\x02\x01\x06\x00'
        header[4:8] = xid
        struct.pack_into('!I', header, 16, ADDRESS)
        header[28:34] = CLIENT
        header[236:240] = b'\x63\x82\x53\x63'
        tlv = bytearray([53, 1, kind])
        for tag, address in ((54, PEER), (1, 0xffffff00), (3, PEER),
                             (51, 42), (58, 16), (59, 28)):
            tlv += bytes([tag, 4]) + struct.pack('!I', address)
        dns = b''.join(struct.pack('!I', address) for address in (PEER, *DNS_EXTRA))
        # Keep the IP datagram inside the client's advertised 576 bytes.
        # RFC 3396 concatenates the main fragment with the overloaded file area.
        main, file = dns[:23], dns[23:]
        tlv += bytes([52, 1, 1, 6, len(main)]) + main
        header[108:172] = bytes([6, len(file)]) + file + bytes([255])
        routes = bytes([0]) + struct.pack('!I', PEER)
        routes += b''.join(struct.pack('!BII', 32, 0xcb007100 + i, PEER) for i in range(24))
        # Split inside a route record to exercise concatenation as well as growth.
        for part in (routes[:110], routes[110:]):
            tlv += bytes([121, len(part)]) + part
        tlv += bytes([26, 2, 5, 120, 255])  # 1400-byte MTU.
        return datagram(BROADCAST, 0xffffffff, 67, 68, bytes(header) + tlv)

    def handle(self, frame):
        assert frame[6:12] == CLIENT, 'foreign source on fixture attachment'
        if frame[12:14] == b'\x08\x06':
            data = frame[14:42]
            source, target = struct.unpack('!I', data[14:18])[0], struct.unpack('!I', data[24:28])[0]
            if not source and target == ADDRESS:
                self.events.append('probe')
            elif source == ADDRESS and target == ADDRESS:
                self.events.append('announcement')
            elif source == ADDRESS and target == PEER:
                arp = bytes.fromhex('0001080006040002') + SERVER + struct.pack('!I', PEER)
                arp += CLIENT + struct.pack('!I', ADDRESS)
                return [(CLIENT + SERVER + b'\x08\x06' + arp).ljust(60, b'\0')]
            return []
        if frame[12:14] != b'\x08\x00':
            return []
        ip = frame[14:]
        length = struct.unpack_from('!H', ip, 2)[0]
        ihl = (ip[0] & 15) * 4
        assert not checksum(ip[:ihl]) and length <= len(ip)
        source, destination = struct.unpack_from('!II', ip, 12)
        if ip[9] == 6:
            if ip[ihl + 13] & 2:
                assert source == ADDRESS and destination == PEER
                self.events.append('syn')
            return []
        if ip[9] != 17:
            return []
        sport, dport, size, _ = struct.unpack_from('!HHHH', ip, ihl)
        assert size == length - ihl
        pseudo = struct.pack('!IIBBH', source, destination, 0, 17, size)
        assert not checksum(pseudo + ip[ihl:length])
        data = ip[ihl + 8:length]
        if dport == 53:
            assert source == ADDRESS and destination == PEER
            end = 12
            while data[end]:
                end += data[end] + 1
            end += 5
            assert data[12:end] == b'\x05lease\x04test\0\0\x01\0\x01'
            self.events.append('dns')
            header = data[:2] + struct.pack('!HHHHH', 0x8180, 1, 1, 0, 0)
            answer = bytes.fromhex('c00c00010001000000010004') + struct.pack('!I', PEER)
            return [datagram(CLIENT, ADDRESS, 53, sport, header + data[12:end] + answer)]
        if (sport, dport) != (68, 67):
            return []
        assert data[:4] == b'\x01\x01\x06\x00' and data[28:34] == CLIENT
        assert data[236:240] == b'\x63\x82\x53\x63'
        xid = data[4:8]
        opt = options(data[240:])
        assert opt[61] == b'\x01' + CLIENT
        kind = opt[53][0]
        if kind == 1:
            assert not source and destination == 0xffffffff and frame[:6] == BROADCAST
            self.events.append('discover')
            if not self.offered:
                self.offered = True
                wrong = struct.pack('!I', struct.unpack('!I', xid)[0] ^ 1)
                return [self.reply(2, wrong), self.reply(2, xid)]
        elif kind == 3 and 54 in opt:
            assert not source and destination == 0xffffffff
            assert opt[54] == struct.pack('!I', PEER) and opt[50] == struct.pack('!I', ADDRESS)
            self.events.append('request')
            return [self.reply(5, xid)]
        elif kind == 3:
            assert source == ADDRESS and 50 not in opt and 54 not in opt
            assert data[12:16] == struct.pack('!I', ADDRESS)
            if destination == PEER:
                assert frame[:6] == SERVER
                self.events.append('renew')
            else:
                assert destination == 0xffffffff and frame[:6] == BROADCAST
                self.events.append('rebind')
            # Withhold the ACK so the guest must expire its own configuration.
        return []

    def run(self, host):
        pending = bytearray()
        try:
            while data := host.recv(65536):
                pending += data
                while len(pending) >= 4:
                    length = struct.unpack_from('!I', pending)[0]
                    assert 14 <= length <= 1514
                    if len(pending) < length + 4:
                        break
                    frame = bytes(pending[4:4 + length])
                    del pending[:4 + length]
                    for response in self.handle(frame):
                        host.sendall(struct.pack('!I', len(response)) + response)
        except Exception as error:
            self.error = error


@contextlib.contextmanager
def link():
    peer = Peer()
    host, guest = socket.socketpair()
    with host, guest:
        thread = threading.Thread(target=peer.run, args=(host,), daemon=True)
        thread.start()
        try:
            yield peer, guest
        finally:
            host.shutdown(socket.SHUT_RDWR)
            thread.join(5)
            assert not thread.is_alive()
            if peer.error:
                raise peer.error
