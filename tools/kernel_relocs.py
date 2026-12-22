# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Build and check the x86-64 kernel's one-shot relocation list.

Only the runtime image moves. Encode each absolute site as its physical
offset from the identity-map origin, with bit 31 marking a 64-bit target.
Refuse new relocation types until their slide semantics are understood.
"""
import argparse
from pathlib import Path
import struct

BASE = 0xffffffff80000000
HEADER = struct.Struct("<16sHHIQQQIHHHHHH")
SECTION = struct.Struct("<IIQQQQIIQQ")
SYMBOL = struct.Struct("<IBBHQQ")
RELA = struct.Struct("<QQq")


def check(ok, reason):
    if not ok:
        raise SystemExit("kernel relocation check failed: " + reason)


class Image:
    def __init__(self, path):
        self.data = path.read_bytes()
        h = HEADER.unpack_from(self.data)
        check(h[0][:6] == b"\x7fELF\x02\x01" and h[1:3] == (2, 62) and h[11] == SECTION.size,
              "expected a linked x86-64 ELF")
        self.sections = [SECTION.unpack_from(self.data, h[6] + i * SECTION.size)
                         for i in range(h[12])]
        strings = self.read(self.sections[h[13]])
        self.names = [strings[s[0]:strings.index(b"\0", s[0])].decode() for s in self.sections]

    def read(self, section):
        return self.data[section[4]:section[4] + section[5]]

    def runtime(self):
        return {name: (s[3], s[5], s[2], self.read(s) if s[1] != 8 else None)
                for name, s in zip(self.names, self.sections)
                if s[2] & 2 and s[3] >= BASE and name != ".fixups"}

    def fixups(self):
        sites = []
        max_slide = (1 << 64) - self.sections[self.names.index(".fixups")][3] - 1
        for reloc in self.sections:
            if reloc[1] != 4:  # SHT_RELA
                continue
            target = self.sections[reloc[7]]
            if not target[2] & 2 or target[3] < BASE:
                continue
            symtab = self.sections[reloc[6]]
            for addr, info, addend in RELA.iter_unpack(self.read(reloc)):
                kind = info & 0xffffffff
                sym = SYMBOL.unpack_from(self.data, symtab[4] + (info >> 32) * SYMBOL.size)
                value = sym[4]
                if kind in (2, 4):  # PC32 and PLT32 keep their relative distances
                    check(value >= BASE, f"cross-image PC-relative site {addr:x}")
                    continue
                check(kind in (1, 10, 11), f"unhandled type {kind} at {addr:x}")
                if value < BASE:  # physical bootstrap symbols stay fixed
                    check(sym[3] != 0, f"unresolved symbol at {addr:x}")
                    continue
                wide = kind == 1  # R_X86_64_64 or R_X86_64_32S
                size = 8 if wide else 4
                check(kind != 10 and target[3] <= addr <= target[3] + target[5] - size, f"invalid site {addr:x}")
                fmt = "<Q" if wide else "<i"
                actual, = struct.unpack_from(fmt, self.data, target[4] + addr - target[3])
                check(actual % (1 << 64) == (value + addend) % (1 << 64), f"linker changed {addr:x}")
                # A compiler can combine a pointer and an index into a
                # positive displacement, e.g. between VGA and kernel data.
                check(wide or actual + max_slide < 1 << 31, f"slide can overflow {addr:x}")
                sites.append((addr - BASE, size))
        check(sites, "no runtime relocations")
        end = 0
        for offset, size in sorted(sites):
            check(end <= offset < 1 << 31, f"overlap or overflow at {offset:x}")
            end = offset + size
            yield offset | ((size == 8) << 31)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--verify", action="store_true")
    parser.add_argument("first", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    first = Image(args.first)
    fixups = list(first.fixups())
    if args.verify:
        final = Image(args.output)
        check(first.runtime() == final.runtime(), "runtime changed between links")
        table = final.sections[final.names.index(".fixups")]
        check(final.read(table) == struct.pack(f"<I{len(fixups)}I", 0, *fixups),
              "incorrect final relocation list")
    else:
        with args.output.open("w") as out:
            print('.section .boot.fixups,"a"', file=out)
            for value in fixups:
                print(f".long {value}", file=out)
            print('.section .note.GNU-stack,"",@progbits', file=out)


if __name__ == "__main__":
    main()
