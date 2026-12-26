# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Host-only metadata and closure tests. No candidate is ever executed."""

import hashlib
import json
from pathlib import Path
import struct
import subprocess
import sys
import tempfile
import zipfile

TOOL = Path(sys.argv[1]).absolute()
sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools/lx'))
import uapi  # noqa: E402 (use the project checker beside the staged tool)


def run(status, *args):
    result = subprocess.run([TOOL, *args], text=True, capture_output=True)
    assert result.returncode == status, (args, result.stdout, result.stderr)
    return result.stdout


def fixture(bits=2, kind=3, overlap=False, stack=6, duplicate=False, count=1):
    # PT_GNU_PROPERTY deliberately has no matching section header. Match
    # the runtime's view even for stripped files.
    note = struct.pack('<III4sIIII', 4, 16, 5, b'GNU', 0xC0000002, 4, bits, 0)
    base = 0x400000 if kind == 2 else 0
    headers = [(1, 5, 0, base, base, 4096, 4096, 4096), (0x6474E551, stack, 0, 0, 0, 0, 0, 16)]
    if kind == 3:
        # Minimal ET_DYN library with a file-backed DT_NULL.
        headers.append((2, 4, 1536, base + 1536, 0, 16, 16, 8))
    if count:
        headers.extend([(0x6474E553, 4, 1024, base + 1024, 0, 32, 32, 8)] * count)
    if overlap:
        headers.append(headers[0])
    if duplicate:
        headers.append(headers[-1])
    buf = bytearray(4096)
    struct.pack_into(
        '<16sHHIQQQIHHHHHH',
        buf,
        0,
        b'\x7fELF\x02\x01\x01',
        kind,
        62,
        1,
        base + 2048,
        64,
        0,
        0,
        64,
        56,
        len(headers),
        0,
        0,
        0,
    )
    for i, header in enumerate(headers):
        struct.pack_into('<IIQQQQQQ', buf, 64 + i * 56, *header)
    buf[1024:1056] = note
    return buf


def versions():
    # One exported version with a parent, one strong and one weak
    # requirement. Use vaddr == offset as in fixture(), with no sections.
    data = fixture()
    strings = b'\0liba.so\0A_2\0A_1\0libb.so\0B_2\0B_1\0'
    data[2048 : 2048 + len(strings)] = strings
    tags = [
        (5, 2048),
        (10, len(strings)),
        (14, 1),
        (1, 17),
        (0x6FFFFFFC, 2304),
        (0x6FFFFFFD, 1),
        (0x6FFFFFFE, 2400),
        (0x6FFFFFFF, 1),
        (0, 0),
    ]
    struct.pack_into('<QQ', data, 64 + 2 * 56 + 32, len(tags) * 16, len(tags) * 16)
    for i, tag in enumerate(tags):
        struct.pack_into('<qQ', data, 1536 + i * 16, *tag)
    struct.pack_into('<HHHHIII', data, 2304, 1, 0, 2, 2, 0, 20, 0)
    struct.pack_into('<IIII', data, 2324, 9, 8, 13, 0)
    struct.pack_into('<HHIII', data, 2400, 1, 2, 17, 16, 0)
    struct.pack_into('<IHHII', data, 2416, 0, 0, 2, 25, 16)
    struct.pack_into('<IHHII', data, 2432, 0, 2, 3, 29, 0)
    return data


with tempfile.TemporaryDirectory(dir=TOOL.parent) as tmp:
    work = Path(tmp)
    elf = work / 'input'
    assert 'Reference execution' in run(0, 'test', '--help')
    run(2, 'test', elf)
    for kind in (2, 3):
        for bits in (0, 1, 2, 3, None):
            data = fixture(0 if bits is None else bits, kind, count=int(bits is not None))
            elf.write_bytes(data)
            marked = bits in (2, 3)
            item = json.loads(run(0, 'inspect', '--json', elf))['objects'][0]
            assert item['sha256'] == hashlib.sha256(data).hexdigest()
            assert item['shstk'] == ('declared' if marked else 'unmarked')
            assert item['x86_feature_1'] == bits
            run(0 if marked else 1, 'check', elf)
            assert elf.read_bytes() == data

    for data in (
        fixture(overlap=True),
        fixture(stack=7),
        fixture(duplicate=True),
        fixture(bits=0, duplicate=True),
        fixture(kind=1),
        fixture()[:100],
    ):
        elf.write_bytes(data)
        run(2, 'inspect', elf)
    for offset, value in ((1024, 0), (1028, 256), (1044, 3), (68, 7)):
        data = fixture()
        struct.pack_into('<I', data, offset, value)
        elf.write_bytes(data)
        run(2, 'inspect', elf)

    # A multi-version library may use v4 instructions without requiring them.
    for prop, bits, level, expected in (
        (0xC0008002, 7, 3, 0),
        (0xC0008002, 8, 3, 1),
        (0xC0008002, 8, 4, 0),
        (0xC0008002, 16, 4, 1),
        (0xC0010002, 8, 3, 0),
    ):
        data = fixture()
        struct.pack_into('<QQ', data, 64 + 3 * 56 + 32, 48, 48)
        struct.pack_into('<I', data, 1028, 32)
        struct.pack_into('<IIII', data, 1056, prop, 4, bits, 0)
        elf.write_bytes(data)
        report = json.loads(run(expected, 'check', '--json', '--isa-level', str(level), elf))
        assert report['objects'][0]['isa_needed'] == (bits if prop == 0xC0008002 else 0)
        assert report['objects'][0]['shstk'] == 'declared'

    # Neither repeated DT_FLAGS_1 (ambiguous PIE identity) nor an audit
    # dependency is accepted in any worker role.
    for tag in (0x6FFFFFFB, 0x6FFFFEFC):
        data = fixture()
        struct.pack_into('<QQ', data, 64 + 2 * 56 + 32, 48, 48)
        struct.pack_into('<qQqQ', data, 1536, 0x6FFFFFFB, 0, tag, 0)
        elf.write_bytes(data)
        run(1, 'check', elf)

    elf.write_bytes(versions())
    item = json.loads(run(0, 'inspect', '--json', elf))['objects'][0]
    assert item['links'] == [
        ['provide', 'liba.so', ''],
        ['need', 'libb.so', ''],
        ['provide', 'liba.so', 'A_2'],
        ['need', 'libb.so', 'B_2'],
    ]
    for offset, value in (
        (2316, 4),
        (2328, 0),
        (2332, 99),
        (2336, 8),
        (2408, 4096),
        (2412, 24),
        (2428, 4),
        (2440, 99),
        (2444, 16),
    ):
        data = versions()
        struct.pack_into('<I', data, offset, value)
        elf.write_bytes(data)
        run(2, 'inspect', elf)

    wheel = work / 'test.whl'
    with zipfile.ZipFile(wheel, 'w') as archive:
        archive.writestr('pure.py', 'raise AssertionError()')
        archive.writestr('foo.so', fixture())
        archive.writestr('../never-extract', fixture(bits=1))
    report = json.loads(run(1, 'check', '--json', wheel))
    assert len(report['objects']) == 2 and len(report['problems']) == 1
    assert not (work / 'never-extract').exists()
    assert not (work.parent / 'never-extract').exists()

    # No ambient host search. Resolve a known program against explicit
    # provider files, including the loader and the versioned C++ runtime.
    runtime = TOOL.parent / 'runtime'
    unresolved = json.loads(run(1, 'check', '--json', runtime))
    assert any('missing library' in p for p in unresolved['problems'])
    assert any('missing interpreter' in p for p in unresolved['problems'])
    directories = [Path('/lib/x86_64-linux-gnu'), Path('/lib64'), Path('/usr/lib64')]
    command = ['check', '--json', runtime]
    for directory in directories:
        command.extend(['-L', directory])
    result = subprocess.run([TOOL, *command], text=True, capture_output=True)
    report = json.loads(result.stdout)
    assert all('no SHSTK declaration' in problem for problem in report['problems'])
    assert any('libstdc++.so.6' in item['requires'] for item in report['objects'])
    assert any(item['soname'] == 'libc.so.6' for item in report['objects'])
    assert report['objects'][0]['relocations']
    assert len(report['checker']['lx-elf']) == 64
    scan = json.loads(run(0, 'inspect', '--json', '--scan', runtime))['objects'][0]
    assert any('longjmp' in name for name in scan['review'])
    # A valid library with the desired filename cannot satisfy a versioned
    # dependency unless its definitions cover all the requested versions.
    bogus = work / 'libstdc++.so.6'
    bogus.write_bytes(fixture())
    missing = json.loads(run(1, *command, bogus))
    assert any('libstdc++.so.6 lacks' in p for p in missing['problems'])

    # Detect both a UAPI mismatch and a lost serial row. The running
    # kernel may know newer names than the pinned table.
    try:
        uapi.inventory(b'0 common write sys_write\n')
    except ValueError as error:
        assert 'mismatched' in str(error)
    else:
        raise AssertionError('wrong Linux syscall assigned to read')
    trace = [
        '60.00 0.000006 6 1 execve',
        '20.00 0.000002 1 2 1 openat',
        '10.00 0.000001 1 1 arch_prctl',
        '10.00 0.000001 1 1 future_call',
        '100.00 0.000010 2 5 1 total',
    ]
    result = uapi.trace([], trace)
    assert result['observed'] == 5 and len(result['calls']) == 4
    try:
        uapi.trace([], trace[:-1])
    except ValueError:
        pass
    else:
        raise AssertionError('accepted truncated strace totals')
    print('Linux ELF layout, SHSTK, wheel and explicit dependency checks passed')
