#!/usr/bin/env python3
"""Reject implicit or inline FP/SIMD state use in production C++ objects."""
import argparse
import re
import subprocess

parser = argparse.ArgumentParser(description=__doc__)
parser.add_argument("--objdump", default="objdump")
parser.add_argument("objects", nargs="+")
args = parser.parse_args()
registers = re.compile(r"%(?:[xyz]mm\d+|mm[0-7]|st(?:\(|\b))")
implicit = re.compile(r"^\s*[0-9a-f]+:\s+(?:f[a-z0-9]+|emms|ldmxcsr|stmxcsr|vzeroupper|vzeroall)\b")
early = re.compile(r"^\s*[0-9a-f]+:\s+(?:andn|bextr|blsr|blsi|blsmsk|tzcnt|lzcnt|shlx|shrx|sarx|rorx|pdep|pext|bzhi|mulx|adcx|adox|popcnt)\b")
for obj in args.objects:
    disassembly = subprocess.check_output([args.objdump, "-d", "--no-show-raw-insn", obj], text=True)
    for line in disassembly.splitlines():
        if registers.search(line) or implicit.search(line):
            raise SystemExit(f"FP/SIMD instruction in GPR-only object {obj}: {line.strip()}")
        if obj.endswith('/cpu_policy.o') and early.search(line):
            raise SystemExit(f"Optional instruction before CPU admission in {obj}: {line.strip()}")
print(f"PASS: {len(args.objects)} production C++ objects obey the GPR-only contract")
