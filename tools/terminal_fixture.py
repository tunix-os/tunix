# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Real keyboard reports and physical display checks shared by port fixtures."""
import time
import json
import re
from pathlib import Path
from iommu_test import qmp_commands


# Match both the bootstrap shell and the disk-default user@host:cwd prompt.
# Callers strip SGR first; the directory may change between commands.
SHELL_PROMPT = re.compile(r'(?:tunix|[\w.-]+@[\w.-]+:[^\r\n]*?)\$ ')


def shell_prompt_count(text):
    return len(SHELL_PROMPT.findall(text))


def has_shell_prompt(text):
    return SHELL_PROMPT.search(text) is not None


class Keyboard:
    def __init__(self, qmp, *, command=None):
        self.command = command or (lambda name, args: qmp_commands(qmp, [(name, args)]))

    punctuation = {
        ' ': 'spc', '\n': 'ret', '\t': 'tab', '-': 'minus', '=': 'equal',
        '[': 'bracket_left', ']': 'bracket_right', ';': 'semicolon',
        "'": 'apostrophe', ',': 'comma', '.': 'dot', '/': 'slash',
        '\\': 'backslash', '`': 'grave_accent',
    }
    shifted = dict(zip('!@#$%^&*()_+{}:"<>?|~',
                       ['1', '2', '3', '4', '5', '6', '7', '8', '9', '0',
                        'minus', 'equal', 'bracket_left', 'bracket_right',
                        'semicolon', 'apostrophe', 'comma', 'dot', 'slash',
                        'backslash', 'grave_accent']))

    def key(self, code):
        self.command('human-monitor-command', {'command-line': 'sendkey ' + code + ' 10'})
        time.sleep(.025)

    def type_text(self, value):
        for character in value:
            code = self.punctuation.get(character, character)
            if character in self.shifted:
                code = 'shift-' + self.shifted[character]
            elif character.isupper():
                code = 'shift-' + character.lower()
            self.key(code)


def verify_display(qmp, serial, expected, *, uefi=False, row=2, column=3, attributes=None, command=None):
    """Check physical text/colors (default cyan); retain JSON, delete captures."""
    command = command or (lambda name, args: qmp_commands(qmp, [(name, args)]))
    attributes = [3] * len(expected) if attributes is None else attributes
    assert len(attributes) == len(expected)
    capture = serial.resolve().with_suffix('.screen.ppm' if uefi else '.vga.bin')
    deadline = time.monotonic() + 2
    while time.monotonic() < deadline:
        try:
            if uefi:
                command('screendump', {'filename': str(capture)})
                magic, dimensions, maximum, pixels = capture.read_bytes().split(b'\n', 3)
                width, height = map(int, dimensions.split())
                assert magic == b'P6' and maximum == b'255' and width >= 640 and height >= 400
                font = Path(__file__).resolve().parents[1] / 'include/tunix/font8x8.h'
                glyphs = {}
                for line in font.read_text().splitlines():
                    values = re.findall(r'0x([0-9A-Fa-f]{2})', line.split('//')[0])
                    scalar = re.search(r'U\+([0-9A-Fa-f]+)', line)
                    if len(values) == 8 and scalar:
                        glyphs[int(scalar[1], 16)] = [int(value, 16) for value in values]
                for col, character in enumerate(expected, column):
                    for y in range(8):
                        for x in range(8):
                            at = ((row * 16 + y * 2) * width + col * 8 + x) * 3
                            red, green, blue = pixels[at:at + 3]
                            lit = bool(glyphs[ord(character)][y] & (1 << x))
                            assert bool(red or green or blue) == lit
                            if lit:
                                color = attributes[col - column] & 15
                                rgb = tuple((170 if color & bit else 0) + (85 if color & 8 else 0)
                                            for bit in (4, 2, 1))
                                if color == 6: rgb = (170, 85, 0)
                                assert (red, green, blue) == rgb
            else:
                command('human-monitor-command', {'command-line': f'pmemsave 0xb8000 4000 "{capture}"'})
                data = capture.read_bytes()[(row * 80 + column) * 2:][:len(expected) * 2]
                assert data[::2] == expected.encode("cp437") and list(data[1::2]) == attributes
            serial.with_suffix('.display.json').write_text(json.dumps(
                dict(transport='GOP' if uefi else 'VGA', row=row, column=column,
                     text=expected, attributes=attributes, verified=True), indent=2) + '\n')
            return
        except AssertionError:
            time.sleep(.03) # Serial emission can precede the final row paint.
        finally:
            capture.unlink(missing_ok=True)
    raise RuntimeError('Terminal text/color did not reach the physical display')
