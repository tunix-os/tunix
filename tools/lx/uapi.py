# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Compare an isolated Linux strace summary with the Tunix dispatch list.

A matching number only indicates a handler. Argument subsets, descriptor
rights and the worker's ceiling still apply. Never generate admission policy.
"""

from pathlib import Path
import re

TABLE = (
    'https://raw.githubusercontent.com/torvalds/linux/v6.18/arch/x86/entry/syscalls/syscall_64.tbl'
)
SHA256 = 'ae37c49896f869681c077b14a4722b7ea3909c1906de31a2e273eacdd496102b'
DISPATCH = Path(__file__).resolve().parents[2] / 'kernel/sys/linux_calls.inc'


def inventory(table):
    calls = {}
    for line in table.decode().splitlines():
        fields = line.partition('#')[0].split()
        if fields and fields[1] in ('common', '64'):
            number = int(fields[0])
            if number in calls:
                raise ValueError(f'duplicate UAPI number {number}')
            calls[number] = dict(number=number, name=fields[2], dispatch='unavailable')
    for line in DISPATCH.read_text().splitlines():
        if not line.strip() or line.startswith('//'):
            continue
        row = re.fullmatch(r'LX_(COMMON|ADAPTED|LOCAL)\((\d+), (\w+)(?:, TU_\w+)?\)', line)
        if not row:
            raise ValueError(f'invalid dispatch entry {line}')
        kind, number, name = row.groups()
        entry = calls.get(int(number))
        if not entry or name != entry['name'] or entry['dispatch'] != 'unavailable':
            raise ValueError(f'mismatched or duplicated syscall {line}')
        entry['dispatch'] = kind.lower()
    return list(calls.values())


def trace(calls, lines):
    """Validate the totals so a truncated serial log cannot lower the count."""
    names = {row['name']: row for row in calls}
    seen = set()
    total = count = errors = 0
    # strace -f -c columns: percent, seconds, usecs/call, calls, [errors], syscall
    row = re.compile(r'\s*\d+\.\d+\s+\d+\.\d+\s+\d+\s+(\d+)\s+(?:(\d+)\s+)?(\w+)\s*')
    for line in lines:
        match = row.fullmatch(line)
        if not match:
            continue
        amount, failed, name = match.groups()
        if name == 'total':
            total = int(amount)
            if errors != int(failed or 0):
                raise ValueError('incomplete strace error counts')
            break
        if name in seen:
            raise ValueError(f'duplicate strace row {name}')
        seen.add(name)
        count += int(amount)
        errors += int(failed or 0)
        entry = names.get(name)
        if entry is None:
            # The running kernel may expose newer syscalls than our baseline.
            entry = dict(name=name, number=None, dispatch='unavailable')
            calls.append(entry)
        entry.update(observed=int(amount), errors=int(failed or 0))
    if not total or count != total or not {'execve', 'openat', 'arch_prctl'} <= seen:
        raise ValueError('incomplete strace summary')
    return dict(table=TABLE, sha256=SHA256, calls=calls, observed=total)
