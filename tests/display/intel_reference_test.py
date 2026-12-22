# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""IG0 offline replay, including undiscovered layouts and malformed firmware."""
from pathlib import Path
import struct
import sys
import unittest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / 'tools'))
from intel_display_replay import available_pipes, child_routes, first_timing, ggtt


def routing_vbt(routes, stride):
    # Minimal VBT with real structure offsets; unused bytes and block order
    # deliberately differ from the firmware capture on the development board.
    children = bytearray()
    for handle, device_type, port, ddc in routes:
        record = bytearray(stride)
        struct.pack_into('<HH', record, 0, handle, device_type)
        record[16], record[19] = port, ddc
        children.extend(record)
    defs = bytes([0, 0, 0, 0, stride]) + children
    return wrap_definitions(defs)


def wrap_definitions(defs):
    section = struct.pack('<BH', 2, len(defs)) + defs
    bdb = struct.pack('<16sHHH', b'BIOS_DATA_BLOCK ', 256, 22, 22 + len(section)) + section
    vbt = bytearray(48)
    vbt[:4] = b'$VBT'
    struct.pack_into('<HHH', vbt, 20, 100, len(vbt), len(vbt) + len(bdb))
    struct.pack_into('<I', vbt, 28, len(vbt))
    return vbt + bdb


class IntelDisplayReplay(unittest.TestCase):
    def test_ggtt(self):
        self.assertEqual(ggtt(0x46d1, 0x2c1, 0x6000000000, 16 << 20), (0x6000800000, 8 << 20))
        self.assertEqual(ggtt(0x46d0, 0x281, 0x84000000, 16 << 20), (0x84800000, 4 << 20))
        for device, control, size in [(0x46d0, 0, 16), (0x46d1, 0x2c1, 12), (0xffff, 0x2c1, 16)]:
            with self.assertRaises(ValueError):
                ggtt(device, control, 0x84000000, size << 20)

    def test_pipe_presence(self):
        self.assertEqual(available_pipes(15, 1 << 22), 7)
        self.assertEqual(available_pipes(7, (1 << 30) | (1 << 28)), 2)
        self.assertEqual(available_pipes(3, 0), 3)

    def test_routes(self):
        real = [(4, 0x60d2, 1, 2), (1, 0x60d2, 0, 1)]
        captured = (Path(__file__).parent / 'ig0/n100-general-definitions.bin').read_bytes()
        self.assertEqual(child_routes(wrap_definitions(captured)), (256, real))
        alternate = [(2, 0x68c6, 8, 3), (0, 0, 0, 0), real[0]]
        for records, stride in [(real, 40), (alternate, 38)]:
            raw = routing_vbt(records, stride)
            self.assertEqual(child_routes(raw), (256, [r for r in records if r[1]]))
            with self.assertRaises(ValueError):
                child_routes(raw[:-1])
            raw[48 + 22 + 3 + 4] = 0
            with self.assertRaises(ValueError):
                child_routes(raw)

    def test_sink(self):
        raw = (Path(__file__).parent / 'ig0/linkr.edid').read_bytes()
        self.assertEqual(first_timing(raw), (1920, 1080, 148500, 2200, 1125, 60))
        with self.assertRaises(ValueError):
            first_timing(raw[:128])
        with self.assertRaises(ValueError):
            first_timing(raw[:-1] + bytes([raw[-1] ^ 1]))


if __name__ == '__main__':
    unittest.main()
