#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Check the production GPR-only domain and the legacy XMM leaf boundaries."""
import argparse
from pathlib import Path
import re
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--objdump", default="objdump")
parser.add_argument("--sha256-leaf", help="kernel SHA-NI assembly object")
parser.add_argument("--pattern-leaf", help="kernel repeated-page assembly object")
parser.add_argument("objects", nargs="+")
args = parser.parse_args()

# Explicit SIMD register operands catch vector use; the second pattern
# checks instructions with implicit FP state even without register operands.
registers = re.compile(r"%(?:[xyz]mm\d+|mm[0-7]|k[0-7]|tmm[0-7]|st(?:\(|\b))")
implicit = re.compile(
    r"^\s*[0-9a-f]+:\s+(?:f[a-z0-9]+|emms|ldmxcsr|stmxcsr|vzeroupper|vzeroall|"
    r"tilerelease|ldtilecfg|sttilecfg)\b"
)

# CPU admission is compiled for the generic ISA. Reject scalar extensions
# there too, because their CPUID gate has not run yet.
early = re.compile(
    r"^\s*[0-9a-f]+:\s+(?:andn|bextr|blsr|blsi|blsmsk|tzcnt|lzcnt|movbe[bwlq]?|"
    r"shlx|shrx|sarx|rorx|pdep|pext|bzhi|mulx|adcx|adox|popcnt)\b"
)


def disassemble(obj):
    return subprocess.check_output([args.objdump, "-d", "--no-show-raw-insn", obj], text=True)


def check_leaf(obj, entry, instruction, count):
    # Even a VEX-encoded 128-bit move can zero upper lanes that the leaf
    # deliberately leaves out of its spill. Check the actual assembler output.
    leaf = disassemble(obj)
    if f"<{entry}>:" not in leaf or instruction not in leaf:
        raise SystemExit(f"Missing {entry} or {instruction} in {obj}")
    forbidden = re.compile(r"^\s*[0-9a-f]+:\s+(?:v\w+|callq?)\b")
    saved = {f"%xmm{i}" for i in range(count)}
    for line in leaf.splitlines():
        if forbidden.search(line) or implicit.search(line) or set(registers.findall(line)) - saved:
            raise SystemExit(f"Unexpected state use in {entry}: {line.strip()}")


if args.sha256_leaf:
    check_leaf(args.sha256_leaf, "tunix_sha256_ni_preserve", "sha256rnds2", 9)
if args.pattern_leaf:
    check_leaf(args.pattern_leaf, "x86_page_pattern", "ptest", 4)

for obj in args.objects:
    admission = Path(obj).name == 'cpu_policy.o'
    sections = subprocess.check_output([args.objdump, "-h", obj], text=True)
    if '.gnu.lto_' in sections:
        raise SystemExit(f"Uncompiled LTO IR cannot satisfy a machine-code GPR audit: {obj}")
    for line in disassemble(obj).splitlines():
        if registers.search(line) or implicit.search(line):
            raise SystemExit(f"FP/SIMD instruction in GPR-only object {obj}: {line.strip()}")
        if admission and early.search(line):
            raise SystemExit(f"Optional instruction before CPU admission in {obj}: {line.strip()}")
print(f"PASS: {len(args.objects)} production C/C++ objects obey the GPR-only contract")
