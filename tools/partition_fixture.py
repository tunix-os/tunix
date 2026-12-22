#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Build disposable partition fixtures as regular files, without mounts/devices."""
import argparse
from pathlib import Path
import struct
import uuid
import zlib

SIZE = 16 * 1024 * 1024
FIRST, COUNT = 2049, 17  # Deliberately not 4-KiB aligned on 512-byte media.
SECOND, SECOND_COUNT = FIRST + COUNT, 32  # Adjacent volumes share a physical cache page.
TYPE = uuid.UUID('0fc63daf-8483-4772-8e79-3d69d8477de4').bytes_le


def image(gpt=True, sector=512, tail_sectors=0):
    size = SIZE + tail_sectors * sector
    sectors = size // sector
    # 4-KiB media needs smaller fixture positions while retaining two extents.
    first, second = (FIRST, SECOND) if sector == 512 else (65, 128)
    data = bytearray(size)
    data[510:512] = b'\x55\xaa'
    if gpt:
        data[450] = 0xee
        struct.pack_into('<II', data, 454, 1, sectors - 1)
        entries = bytearray(16384)
        for n, (start, count) in enumerate(((first, COUNT), (second, SECOND_COUNT))):
            # Keep one empty on-disk slot between the entries.
            offset = n * 2 * 128
            entries[offset:offset+16] = TYPE
            entries[offset+16:offset+32] = uuid.UUID(int=n + 2).bytes_le
            struct.pack_into('<QQQ', entries, offset + 32, start, start + count - 1, 0)
            label = f'tunix-test-{n}'.encode('utf-16-le')
            entries[offset+56:offset+56+len(label)] = label
        blocks = len(entries) // sector
        for current, other, table in ((1, sectors-1, 2), (sectors-1, 1, sectors-1-blocks)):
            header = bytearray(sector)
            struct.pack_into('<8sIIIIQQQQ16sQIII', header, 0, b'EFI PART', 0x10000,
                             92, 0, 0, current, other, 2+blocks, sectors-2-blocks,
                             uuid.UUID(int=1).bytes_le, table, 128, 128, zlib.crc32(entries))
            struct.pack_into('<I', header, 16, zlib.crc32(header[:92]))
            data[current*sector:(current+1)*sector] = header
            data[table*sector:table*sector+len(entries)] = entries
    else:
        for slot, start, count, kind in ((0, first, COUNT, 0x83), (2, second, SECOND_COUNT, 0x0c)):
            entry = 446 + slot * 16
            data[entry+4] = kind
            struct.pack_into('<II', data, entry+8, start, count)
    for n, (start, count) in enumerate(((first, COUNT), (second, SECOND_COUNT))):
        data[start*sector:(start+count)*sector] = bytes((i * 17 + n * 31) & 255 for i in range(count*sector))
    return data


def wide_image():
    """130 occupied slots and a 256-entry table on disposable 512-byte media."""
    sector = 512
    data = bytearray(SIZE)
    sectors = len(data) // sector
    data[510:512] = b'\x55\xaa'
    data[450] = 0xee
    struct.pack_into('<II', data, 454, 1, sectors - 1)
    entries = bytearray(256 * 128)
    blocks = len(entries) // sector
    for slot in range(1, 131):
        start = FIRST + (slot - 1) * 8
        struct.pack_into('<16s16sQQQ', entries, (slot - 1) * 128, TYPE,
                         uuid.UUID(int=slot + 1).bytes_le, start, start + 7, 0)
        if slot == 130:
            marker = b'high partition\n'
            data[start * sector:start * sector + len(marker)] = marker
    for current, other, table in ((1, sectors - 1, 2), (sectors - 1, 1, sectors - 1 - blocks)):
        header = bytearray(sector)
        struct.pack_into('<8sIIIIQQQQ16sQIII', header, 0, b'EFI PART', 0x10000,
                         92, 0, 0, current, other, 2 + blocks, sectors - 2 - blocks,
                         uuid.UUID(int=1).bytes_le, table, 256, 128, zlib.crc32(entries))
        struct.pack_into('<I', header, 16, zlib.crc32(header[:92]))
        data[current * sector:(current + 1) * sector] = header
        data[table * sector:table * sector + len(entries)] = entries
    return data


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    for sector in (512, 1024, 2048, 4096):
        for gpt in (False, True):
            (args.output / f'{"gpt" if gpt else "mbr"}-{sector}.raw').write_bytes(image(gpt, sector))
