#!/usr/bin/env python3
"""Reject implicit or inline FP/SIMD state use in production C/C++ objects."""
import argparse
import re
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--objdump", default="objdump")
parser.add_argument("objects", nargs="+")
args = parser.parse_args()

# Explicit SIMD register operands catch vector use; the second pattern
# checks instructions with implicit FP state even without register operands.
registers = re.compile(r"%(?:[xyz]mm\d+|mm[0-7]|k[0-7]|tmm[0-7]|st(?:\(|\b))")
implicit = re.compile(r"^\s*[0-9a-f]+:\s+(?:f[a-z0-9]+|emms|ldmxcsr|stmxcsr|vzeroupper|vzeroall|tilerelease|ldtilecfg|sttilecfg)\b")

# CPU admission is compiled for the generic ISA. Reject scalar extensions
# there too, because their CPUID gate has not run yet.
early = re.compile(r"^\s*[0-9a-f]+:\s+(?:andn|bextr|blsr|blsi|blsmsk|tzcnt|lzcnt|shlx|shrx|sarx|rorx|pdep|pext|bzhi|mulx|adcx|adox|popcnt)\b")
for obj in args.objects:
    sections = subprocess.check_output([args.objdump, "-h", obj], text=True)
    if '.gnu.lto_' in sections:
        raise SystemExit(f"Uncompiled LTO IR cannot satisfy a machine-code GPR audit: {obj}")
    disassembly = subprocess.check_output([args.objdump, "-d", "--no-show-raw-insn", obj], text=True)
    for line in disassembly.splitlines():
        if registers.search(line) or implicit.search(line):
            raise SystemExit(f"FP/SIMD instruction in GPR-only object {obj}: {line.strip()}")
        if obj.endswith('/cpu_policy.o') and early.search(line):
            raise SystemExit(f"Optional instruction before CPU admission in {obj}: {line.strip()}")
print(f"PASS: {len(args.objects)} production C/C++ objects obey the GPR-only contract")
