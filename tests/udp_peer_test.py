#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Reject malformed/missing wire evidence independently of the native stack."""
import struct
import sys
from pathlib import Path
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from internet_peer import checksum
from udp_peer import UdpPeer


def datagram(peer, payload):
    data = struct.pack('!HHHH', 50000, 9000, 8 + len(payload), 0) + payload
    pseudo = struct.pack('!IIBBH', peer.remote, peer.local, 0, 17, len(data))
    return data[:6] + struct.pack('!H', checksum(pseudo + data) or 65535) + data[8:]


def frame(peer, data, flags=0, ident=13):
    header = struct.pack('!BBHHHBBHII', 0x45, 0, 20 + len(data), ident, flags, 64, 17,
                         0, peer.remote, peer.local)
    header = header[:10] + struct.pack('!H', checksum(header)) + header[12:]
    return (peer.mac + peer.guest + b'\x08\x00' + header + data).ljust(60, b'\0')


class EvidenceTests(unittest.TestCase):
    def test_echo(self):
        for payload in (b'', b'wire'):
            peer = UdpPeer(0)
            packet = frame(peer, datagram(peer, payload))
            self.assertTrue(peer.handles(packet))
            self.assertEqual(len(peer.handle(packet)), 1)
            self.assertEqual(peer.datagrams, 1)

    def test_checksum_refusal(self):
        peer = UdpPeer(1)
        data = bytearray(datagram(peer, b'wire')); data[-1] ^= 1
        with self.assertRaisesRegex(RuntimeError, 'payload/checksum'):
            peer.handle(frame(peer, data))
        self.assertEqual(peer.datagrams, 0)

    def test_reassembly_and_reversed_reply(self):
        peer = UdpPeer(0)
        data = datagram(peer, bytes(i % 251 for i in range(2500)))
        self.assertEqual(peer.handle(frame(peer, data[1480:], 1480 // 8)), [])
        self.assertEqual(peer.datagrams, 0)
        replies = peer.handle(frame(peer, data[:1480], 0x2000))
        self.assertEqual(len(replies), 2)
        self.assertEqual(struct.unpack('!H', replies[0][20:22])[0], 1480 // 8)
        self.assertEqual(peer.datagrams, 1)
        self.assertFalse(peer.fragments)

    def test_overlap(self):
        peer = UdpPeer(0)
        data = datagram(peer, bytes(i % 251 for i in range(2500)))
        packet = frame(peer, data[:1480], 0x2000)
        self.assertEqual(peer.handle(packet), [])
        with self.assertRaisesRegex(RuntimeError, 'fragment overlap'):
            peer.handle(packet)


if __name__ == '__main__':
    unittest.main()
