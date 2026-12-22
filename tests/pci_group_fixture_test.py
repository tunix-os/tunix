#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Reject malformed fixture configuration rather than fabricating ACS evidence."""
import sys
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / 'tools'))
from pci_group_fixture import find_extended


class Capabilities(unittest.TestCase):
    def test_walk(self):
        records = {0x100: (0x148 << 20) | 1, 0x148: 0x1000d}
        self.assertEqual(find_extended(records.__getitem__, 13), 0x148)

    def test_refusal(self):
        for records in ({0x100: 0}, {0x100: 0xffffffff},
                        {0x100: (0x100 << 20) | 1},
                        {0x100: (0x148 << 20) | 1, 0x148: (0x100 << 20) | 2},
                        {0x100: (0x101 << 20) | 1},
                        {0x100: (0xfc << 20) | 1}):
            with self.subTest(records=records), self.assertRaises(RuntimeError):
                find_extended(records.__getitem__, 13)


if __name__ == '__main__':
    unittest.main()
