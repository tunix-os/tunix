# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Offline ADL-N reference calculations. These observations confer no device authority."""
import argparse
import base64
import json
from pathlib import Path
import re
import struct
import subprocess
import tempfile


def word(data, offset):
    return struct.unpack_from('<H', data, offset)[0]


def child_routes(vbt):
    """Read the common routing fields from BDB_GENERAL_DEFINITIONS."""
    if len(vbt) < 48 or vbt[:4] != b'$VBT':
        raise ValueError('invalid VBT header')
    header, size = struct.unpack_from('<HH', vbt, 22)
    bdb = int.from_bytes(vbt[28:32], 'little')
    if not 48 <= header <= bdb <= size - 22 or size > len(vbt):
        raise ValueError('invalid VBT extent')
    if vbt[bdb:bdb + 16] != b'BIOS_DATA_BLOCK ':
        raise ValueError('invalid BDB signature')
    version, start, length = struct.unpack_from('<HHH', vbt, bdb + 16)
    if not 22 <= start <= length <= size - bdb:
        raise ValueError('invalid BDB extent')
    pos, end = bdb + start, bdb + length
    while pos + 3 <= end:
        kind, length = struct.unpack_from('<BH', vbt, pos)
        pos += 3
        if kind == 53 and pos < end and vbt[pos] >= 3:
            if end - pos < 5:
                raise ValueError('short MIPI sequence header')
            length = int.from_bytes(vbt[pos + 1:pos + 5], 'little')
        if length > end - pos:
            raise ValueError('invalid section extent')
        if kind == 2:
            data = vbt[pos:pos + length]
            if length < 5 or data[4] < 33 or (length - 5) % data[4]:
                raise ValueError('invalid child record geometry')
            return version, [(word(data, i), word(data, i + 2), data[i + 16], data[i + 19])
                             for i in range(5, length, data[4]) if word(data, i + 2)]
        pos += length
    raise ValueError('missing general definitions')


def ggtt(device, control, bar_start, bar_bytes):
    # i915 v6.12 INTEL_ADLN_IDS, gen8_get_total_gtt_size and gen6_gttadr_offset.
    if device not in (0x46d0, 0x46d1, 0x46d2, 0x46d3, 0x46d4):
        raise ValueError('unreviewed display family')
    ggms = (control >> 6) & 3
    size = (1 << ggms) << 20 if ggms else 0
    offset = 8 << 20
    if not size or bar_bytes < offset + size or not 0 < bar_start <= (1 << 64) - bar_bytes:
        raise ValueError('missing GGTT window')
    return bar_start + offset, size


def available_pipes(mask, dfsm):
    for pipe, disable_bit in enumerate((30, 21, 28, 22)):
        if dfsm & (1 << disable_bit):
            mask &= ~(1 << pipe)
    return mask


def first_timing(edid):
    """Read a progressive base-block detailed timing. Other modes are outside this replay."""
    if len(edid) < 128 or edid[:8] != bytes.fromhex('00ffffffffffff00'):
        raise ValueError('invalid EDID header')
    if len(edid) != (edid[126] + 1) * 128 or any(sum(edid[i:i + 128]) % 256 for i in range(0, len(edid), 128)):
        raise ValueError('invalid EDID extent or checksum')
    d = edid[54:72]
    if not word(d, 0) or d[17] & 0x80:
        raise ValueError('expected a progressive detailed timing')
    clock = word(d, 0) * 10
    width, blank_x = d[2] + ((d[4] & 240) << 4), d[3] + ((d[4] & 15) << 8)
    height, blank_y = d[5] + ((d[7] & 240) << 4), d[6] + ((d[7] & 15) << 8)
    total_x, total_y = width + blank_x, height + blank_y
    if not (width and height and blank_x and blank_y):
        raise ValueError('invalid mode totals')
    divisor = total_x * total_y
    return width, height, clock, total_x, total_y, (clock * 1000 + divisor // 2) // divisor


def replay(card):
    if card['pci']['vendor'] != '0x8086':
        raise ValueError('unexpected PCI vendor')
    config = base64.b64decode(card['config_base64'], validate=True)
    begin, end, _ = (int(x, 16) for x in card['pci']['resource'].splitlines()[0].split())
    window = ggtt(int(card['pci']['device'], 16), word(config, 0x50), begin, end - begin + 1)
    version, routes = child_routes(base64.b64decode(card['vbt_base64'], validate=True))
    modes = {}
    for name, connector in card['connectors'].items():
        if connector['enabled'] != 'enabled':
            continue
        modes[name] = first_timing(base64.b64decode(connector['edid_base64'], validate=True))
    return dict(ggtt=window, bdb=version, routes=routes, preferred_base_dtd=modes)


def compare_igt(card, result):
    """Decode the identical binary with IGT and compare every populated child."""
    with tempfile.TemporaryDirectory() as temp:
        rom = Path(temp) / 'reference.vbt'
        rom.write_bytes(base64.b64decode(card['vbt_base64'], validate=True))
        output = subprocess.check_output(['intel_vbt_decode', '--file=' + str(rom),
                                          '--devid=' + card['pci']['device'], '--block=2'], text=True)
    routes = []
    for child in output.split('Child device info:')[1:]:
        fields = [re.search(pattern, child) for pattern in
                  (r'Device handle: (0x[0-9a-fA-F]+)', r'Device type: (0x[0-9a-fA-F]+)',
                   r'DVO Port: [^\n]*?\((0x[0-9a-fA-F]+)\)', r'DDC pin: (0x[0-9a-fA-F]+)')]
        if not all(fields):
            raise ValueError('unrecognized intel_vbt_decode child output')
        routes.append(tuple(int(field[1], 16) for field in fields))
    if routes != result['routes']:
        raise ValueError(f'IGT routing disagreement: {routes} != {result["routes"]}')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('capture', type=Path)
    parser.add_argument('--compare-igt', action='store_true')
    args = parser.parse_args()
    for card in json.loads(args.capture.read_text())['cards']:
        result = replay(card)
        if args.compare_igt:
            compare_igt(card, result)
        print(json.dumps(result, indent=2))
