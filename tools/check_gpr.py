#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Check the production GPR-only domain and the SHA-NI register boundary."""
import argparse
import re
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--objdump", default="objdump")
parser.add_argument("--sha256-leaf", help="kernel SHA-NI assembly object")
parser.add_argument("objects", nargs="+")
args = parser.parse_args()

# Explicit SIMD register operands catch vector use; the second pattern
# checks instructions with implicit FP state even without register operands.
registers = re.compile(r"%(?:[xyz]mm\d+|mm[0-7]|k[0-7]|tmm[0-7]|st(?:\(|\b))")
implicit = re.compile(r"^\s*[0-9a-f]+:\s+(?:f[a-z0-9]+|emms|ldmxcsr|stmxcsr|vzeroupper|vzeroall|tilerelease|ldtilecfg|sttilecfg)\b")

# CPU admission is compiled for the generic ISA. Reject scalar extensions
# there too, because their CPUID gate has not run yet.
early = re.compile(r"^\s*[0-9a-f]+:\s+(?:andn|bextr|blsr|blsi|blsmsk|tzcnt|lzcnt|shlx|shrx|sarx|rorx|pdep|pext|bzhi|mulx|adcx|adox|popcnt)\b")

def disassemble(obj):
    return subprocess.check_output([args.objdump, "-d", "--no-show-raw-insn", obj], text=True)


if args.sha256_leaf:
    # Even a VEX-encoded 128-bit move can zero upper lanes that the leaf
    # deliberately leaves out of its spill. Check the actual assembler output.
    leaf = disassemble(args.sha256_leaf)
    if "<tunix_sha256_ni_preserve>:" not in leaf or "sha256rnds2" not in leaf:
        raise SystemExit("Missing kernel SHA-NI preservation entry or rounds")
    forbidden = re.compile(r"^\s*[0-9a-f]+:\s+(?:v\w+|callq?)\b")
    saved = {f"%xmm{i}" for i in range(9)}
    for line in leaf.splitlines():
        if forbidden.search(line) or implicit.search(line) or set(registers.findall(line)) - saved:
            raise SystemExit(f"Unexpected state use in SHA-NI leaf: {line.strip()}")

for obj in args.objects:
    sections = subprocess.check_output([args.objdump, "-h", obj], text=True)
    if '.gnu.lto_' in sections:
        raise SystemExit(f"Uncompiled LTO IR cannot satisfy a machine-code GPR audit: {obj}")
    for line in disassemble(obj).splitlines():
        if registers.search(line) or implicit.search(line):
            raise SystemExit(f"FP/SIMD instruction in GPR-only object {obj}: {line.strip()}")
        if obj.endswith('/cpu_policy.o') and early.search(line):
            raise SystemExit(f"Optional instruction before CPU admission in {obj}: {line.strip()}")
print(f"PASS: {len(args.objects)} production C/C++ objects obey the GPR-only contract")
