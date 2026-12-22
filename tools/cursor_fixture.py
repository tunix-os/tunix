# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Verify actual VGA/GOP cursor phases without retaining framebuffer captures."""
import json
import re
import time
from pathlib import Path
from iommu_test import qmp_commands


def exercise(qmp, serial, keyboard, wait, *, uefi=False):
    capture = serial.resolve().with_suffix('.cursor.ppm' if uefi else '.cursor.bin')
    font = Path(__file__).resolve().parents[1] / 'include/tunix/font8x8.h'
    glyphs = []
    for line in font.read_text().splitlines():
        values = re.findall(r'0x([0-9A-Fa-f]{2})', line.split('//')[0])
        if len(values) == 8:
            glyphs.append([int(value, 16) for value in values])

    def sample(shape):
        try:
            if not uefi:
                qmp_commands(qmp, [('human-monitor-command', {
                    'command-line': f'pmemsave 0xb8000 4000 "{capture}"'})])
                value = int.from_bytes(capture.read_bytes()[1600:1602], 'little')
                return 'off' if value == 0x0758 else 'on' if value == {
                    'underline': 0x075f, 'block': 0x7058, 'bar': 0x077c}[shape] else None
            qmp_commands(qmp, [('screendump', {'filename': str(capture)})])
            magic, dimensions, maximum, pixels = capture.read_bytes().split(b'\n', 3)
            width, height = map(int, dimensions.split())
            assert magic == b'P6' and maximum == b'255' and width >= 640 and height >= 400
            observed = []
            for y in range(16):
                for x in range(8):
                    at = ((160 + y) * width + x) * 3
                    observed.append(tuple(pixels[at:at + 3]))
            for phase in ('on', 'off'):
                expected = []
                for y in range(16):
                    for x in range(8):
                        lit = bool(glyphs[ord('X')][y // 2] & (1 << x))
                        if phase == 'on':
                            if shape == 'block': lit = not lit
                            elif shape == 'underline': lit |= y >= 14
                            elif shape == 'bar': lit |= x < 2
                        expected.append((170, 170, 170) if lit else (0, 0, 0))
                if observed == expected:
                    return phase
            return None
        finally:
            capture.unlink(missing_ok=True)

    start = serial.stat().st_size
    keyboard.type_text('/usr/bin/vim-smoke cursor\n')
    records = []
    for stage, (shape, blinking, hidden) in enumerate([
            ('underline', True, False), ('block', False, False),
            ('underline', False, False), ('block', True, False),
            ('bar', False, False), ('block', False, True)]):
        wait('Cursor-stage-' + str(stage), start)
        seen = set()
        deadline = time.monotonic() + (1.4 if blinking else .65)
        while time.monotonic() < deadline:
            phase = sample(shape)
            if phase:
                seen.add(phase)
            time.sleep(.04)
        expected = {'on', 'off'} if blinking else {'off'} if hidden else {'on'}
        if seen != expected:
            raise RuntimeError(f'Cursor stage {stage} {shape}: expected {expected}, got {seen}')
        records.append(dict(shape=shape, blinking=blinking, hidden=hidden, phases=sorted(seen)))
        keyboard.key('spc')
    wait('Cursor shapes, blink phases and glyph restoration passed', start)
    wait(None, start)
    serial.with_suffix('.cursor.json').write_text(json.dumps(dict(
        display='GOP' if uefi else 'VGA', stages=records), indent=2) + '\n')
