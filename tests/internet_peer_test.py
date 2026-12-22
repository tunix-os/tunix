#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Failure checks for the independent live Internet evidence collector."""
import sys
from pathlib import Path
import unittest
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from internet_peer import Peer, checksum

class EvidenceTests(unittest.TestCase):
    def test_checksum(self):
        self.assertEqual(checksum(bytes.fromhex('0001f203f4f5f6f7')), 0x220d)
        self.assertEqual(checksum(b'\1'), 0xfeff)

    def test_missing_session(self):
        with self.assertRaises(RuntimeError):
            Peer(0).verify(3)

    def test_wrong_interface_arp(self):
        peer = Peer(0)
        request = (b'\xff' * 6 + peer.guest + bytes.fromhex('0806') +
                   bytes.fromhex('0001080006040001') + peer.guest +
                   bytes.fromhex('0a000201') + b'\0' * 6 + bytes.fromhex('0a000202'))
        with self.assertRaisesRegex(RuntimeError, 'crossed interfaces'):
            peer.handle(request.ljust(60, b'\0'))

    def test_arp_is_not_completion(self):
        peer = Peer(0)
        request = (b'\xff' * 6 + peer.guest + bytes.fromhex('0806') +
                   bytes.fromhex('0001080006040001') + peer.guest +
                   bytes.fromhex('0a000101') + b'\0' * 6 + bytes.fromhex('0a000102'))
        self.assertEqual(len(peer.handle(request.ljust(60, b'\0'))), 1)
        with self.assertRaises(RuntimeError):
            peer.verify(1)
        with self.assertRaisesRegex(RuntimeError, 'unexpected ARP retry'):
            peer.handle(request.ljust(60, b'\0'))

if __name__ == '__main__':
    unittest.main()
