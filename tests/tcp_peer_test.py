#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Qualify the independent loss/reorder fixture before relying on its evidence."""
from pathlib import Path
import struct
import sys
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from internet_peer import checksum
from tcp_peer import TcpPeer


def request(peer, seq, flags, payload=b''):
    tcp = struct.pack('!HHIIBBHHH', 12345, 9001, seq, 0xfffffff1, 0x50, flags, 32768, 0, 0) + payload
    pseudo = struct.pack('!IIBBH', peer.remote, peer.local, 0, 6, len(tcp))
    tcp = tcp[:16] + struct.pack('!H', checksum(pseudo + tcp)) + tcp[18:]
    ip = struct.pack('!BBHHHBBHII', 0x45, 0, 20 + len(tcp), 1, 0x4000, 64, 6, 0, peer.remote, peer.local)
    ip = ip[:10] + struct.pack('!H', checksum(ip)) + ip[12:]
    return (peer.mac + peer.guest + b'\x08\x00' + ip + tcp).ljust(60, b'\0')


def main():
    peer = TcpPeer(0)
    syn = request(peer, 100, 2)
    assert not peer.handle(syn)
    reply = peer.handle(syn)
    assert len(reply) == 1 and reply[0][47] == 0x12
    assert not peer.handle(request(peer, 101, 16))
    for offset in range(0, 6000, 1200):
        reply = peer.handle(request(peer, 101 + offset, 24, peer.payload[offset:offset + 1200]))
        if offset in (0, 2400):
            assert not reply
        else:
            assert len(reply) == 1 and reply[0][47] == 16
    assert peer.completed == 0
    assert len(peer.handle(request(peer, 101, 24, peer.payload[:1200]))) == 1
    reply = peer.handle(request(peer, 2501, 24, peer.payload[2400:3600]))
    assert len(reply) == 6 and peer.completed == 1
    for frame, offset in zip(reply[1:], reversed(range(0, 6000, 1200))):
        ip, tcp = frame[14:34], frame[34:]
        assert not checksum(ip)
        size = int.from_bytes(ip[2:4], 'big') - 20
        tcp = tcp[:size]
        assert not checksum(struct.pack('!IIBBH', peer.local, peer.remote, 0, 6, size) + tcp)
        assert int.from_bytes(tcp[4:8], 'big') == (0xfffffff1 + offset) & 0xffffffff
        assert tcp[20:] == peer.payload[offset:offset + 1200]
    fin = peer.handle(request(peer, 6101, 17))
    assert len(fin) == 2 and fin[-1][47] == 17
    peer.verify(1)
    malformed = bytearray(syn)
    malformed[50] ^= 1
    try:
        peer.handle(malformed)
    except RuntimeError:
        pass
    else:
        raise AssertionError('peer accepted corrupt TCP checksum')
    print('network TCP peer: checksums, deterministic losses, SACK and wrapping reorder passed')


if __name__ == '__main__':
    main()
