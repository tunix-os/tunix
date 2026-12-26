#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Inspect ELF and wheel inputs offline, or run a pinned Linux KVM reference."""

import argparse
from collections import Counter, deque
import hashlib
import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import sys
import tempfile
import zipfile

# The build-tree entry is a symlink. Its directory owns the matching native
# helper, guest fixtures and reports, including for out-of-tree BUILD_DIRs.
HERE = Path(__file__).absolute().parent
HELPER = HERE / 'lx-elf'
INTERPRETER = '/lib64/ld-linux-x86-64.so.2'


def digest(stream):
    stream.seek(0)
    return hashlib.file_digest(stream, 'sha256').hexdigest()


def checker(scan):
    """Identify both the policy reader and the tools producing its evidence."""
    ids = {}
    for name, path in (('lxqualify', Path(__file__)), ('lx-elf', HELPER)):
        with path.open('rb') as source:
            ids[name] = digest(source)
    for tool in ('readelf', 'objdump') if scan else ('readelf',):
        ids[tool] = subprocess.check_output([tool, '--version'], text=True).splitlines()[0]
    return ids


def matches(stream, command, pattern):
    """Stream the large relocation/disassembly listings a line at a time."""
    fd = stream.fileno()
    with (
        tempfile.TemporaryFile(dir=HERE) as errors,
        subprocess.Popen(
            [*command, f'/proc/self/fd/{fd}'],
            pass_fds=(fd,),
            env=dict(os.environ, LC_ALL='C'),
            stdout=subprocess.PIPE,
            stderr=errors,
            encoding='utf-8',
            errors='replace',
        ) as child,
    ):
        for line in child.stdout:
            yield from pattern.findall(line)
        if child.wait() or errors.tell():
            errors.seek(0)
            raise ValueError(
                errors.read().decode(errors='replace').strip() or f'{command[0]} failed'
            )


def inspect_elf(stream, name, scan):
    result = subprocess.run([HELPER], stdin=stream, capture_output=True, text=True)
    if result.returncode:
        raise ValueError(f'{name}: {result.stderr.strip()}')
    header, *rows = result.stdout.splitlines()
    kind, shstk, mask, linkage, interp, roles, minimum = header.split('\t')
    if interp and interp != INTERPRETER:
        raise ValueError(f'{name}: unsupported interpreter {interp}')
    links = [line.split('\t') for line in rows]
    needed, sonames = [], []
    requires, provides = {}, []
    for action, provider, version in links:
        if action == 'provide':
            (provides if version else sonames).append(version or provider)
        elif version:
            requires.setdefault(provider, []).append(version)
        else:
            needed.append(provider)
    relocations = Counter(matches(stream, ['readelf', '-WrD'], re.compile(r'\bR_X86_64_\w+')))
    item = dict(
        path=name,
        type=kind,
        shstk=shstk,
        sha256=digest(stream),
        interpreter=interp,
        x86_feature_1=None if mask == '-' else int(mask),
        isa_needed=int(minimum),
        roles=roles.split(),
        dynamic_table=linkage == 'dynamic',
        relocations=relocations,
        needed=needed,
        requires=requires,
        provides=provides,
        links=links,
        soname=sonames[0] if sonames else None,
    )
    if scan:
        # Positive review hints only. Absence cannot prove arbitrary code safe.
        hints = re.compile(
            r'\b(?:[\w]*longjmp(?:_chk)?|[\w]*setjmp|(?:get|set|swap|make)context|'
            r'_Unwind_\w+|incssp[qdl]?|saveprevssp|rstorssp|wrss[qdl]?|rdssp[qdl]?)\b'
        )
        item['review'] = sorted(
            set(matches(stream, ['objdump', '-d', '--no-show-raw-insn'], hints))
        )
    return item


def identity(stream):
    stat = os.fstat(stream.fileno())
    return stat.st_size, stat.st_ctime_ns, stat.st_mtime_ns


def inspect_file(path, scan):
    objects = []
    with path.open('rb') as source:
        initial = identity(source)
        if path.suffix == '.whl':
            with zipfile.ZipFile(source) as archive:
                for member in archive.infolist():
                    if member.is_dir():
                        continue
                    with archive.open(member) as data:
                        magic = data.read(4)
                        if magic != b'\x7fELF':
                            continue
                        with tempfile.TemporaryFile(dir=HERE) as tmp:
                            tmp.write(magic)
                            shutil.copyfileobj(data, tmp)
                            tmp.flush()
                            objects.append(inspect_elf(tmp, f'{path}!{member.filename}', scan))
            sha = digest(source)
        else:
            objects.append(inspect_elf(source, str(path), scan))
            sha = objects[0]['sha256']
        if initial != identity(source):
            raise ValueError(f'{path} changed during inspection')
    return objects, sha


def inventory(args):
    # This is an explicit set of files, not the host's library search order.
    # Every provider is identified by file content, never just by SONAME.
    objects, files, problems = [], {}, []
    providers, pending = {}, deque()
    conflicts, references = set(), set()

    def add(path):
        if str(path) in files:
            return
        entries, files[str(path)] = inspect_file(path, args.scan)
        objects.extend(entries)
        for item in entries:
            basename = Path(item['path']).name
            for alias in {basename, item['soname']} - {None}:
                previous = providers.setdefault(alias, item)
                if previous['sha256'] != item['sha256']:
                    conflicts.add(alias)
            if item['soname']:
                references.add(item['soname'])
            pending.append(item)

    for path in args.paths:
        add(path)
    if args.action == 'check':
        while pending:
            obj = pending.popleft()
            if not obj['roles']:
                problems.append(obj['path'] + ': no supported Linux image role')
            if obj['isa_needed'] >> args.isa_level:
                problems.append(
                    f"{obj['path']}: ISA mask {obj['isa_needed']:#x} exceeds "
                    f"x86-64-v{args.isa_level}"
                )
            if obj['shstk'] != 'declared':
                problems.append(obj['path'] + ': no SHSTK declaration')
            deps = set(obj['needed']) | set(obj['requires'])
            if obj['interpreter']:
                deps.add(Path(obj['interpreter']).name)
            references.update(deps)
            for lib in sorted(deps):
                if '/' in lib or lib in ('.', '..'):
                    raise ValueError('invalid dependency name')
                if lib not in providers:
                    for directory in args.library_dir:
                        candidate = directory / lib
                        if candidate.is_file():
                            add(candidate)
                            break
                provider = providers.get(lib)
                role = (
                    'interpreter'
                    if obj['interpreter'] and lib == Path(obj['interpreter']).name
                    else 'library'
                )
                if not provider or role not in provider['roles']:
                    problems.append(f"{obj['path']}: missing {role} {lib}")
                    continue
                missing = set(obj['requires'].get(lib, [])) - set(provider['provides'])
                if missing:
                    problems.append(f"{obj['path']}: {lib} lacks {sorted(missing)}")
    # Distinct private plugins (e.g. package._speedups) may have the same
    # basename. Only a SONAME or a dependency edge selects a global provider.
    for alias in sorted(conflicts & references):
        problems.append('ambiguous provider for ' + alias)
    return dict(
        format=1,
        operation=args.action,
        checker=checker(args.scan),
        files=files,
        objects=objects,
        problems=problems,
    )


def main():
    if sys.argv[1:2] == ['verify']:
        sys.dont_write_bytecode = True
        from qualification import review_command

        return review_command(HERE, sys.argv[2:])
    if sys.argv[1:2] == ['test']:
        # Never accept a user-supplied program for the reference workload.
        sys.dont_write_bytecode = True
        from linux_guest import run

        return run(HERE, sys.argv[2:])
    parser = argparse.ArgumentParser(
        description=__doc__, epilog='See also lxqualify test --help and lxqualify verify --help.'
    )
    parser.add_argument(
        'action',
        choices=['inspect', 'check'],
        help='inventory only, or require declared SHSTK and dependency closure',
    )
    parser.add_argument('paths', type=Path, nargs='+')
    parser.add_argument(
        '-L',
        '--library-dir',
        type=Path,
        action='append',
        default=[],
        help='explicit provider directory for check (repeatable)',
    )
    parser.add_argument(
        '--isa-level',
        type=int,
        choices=[3, 4],
        default=3,
        help='maximum required x86-64 psABI level accepted by check (default v3)',
    )
    parser.add_argument('--json', action='store_true', help='print a content-addressed inventory')
    parser.add_argument('--scan', action='store_true', help='include objdump control-flow hints')
    args = parser.parse_intermixed_args()
    if args.action == 'inspect' and args.library_dir:
        parser.error('use check with -L')
    try:
        report = inventory(args)
    except (OSError, ValueError, zipfile.BadZipFile, RuntimeError) as exc:
        parser.error(str(exc))
    if args.json:
        print(json.dumps(report, indent=2, sort_keys=True))
    else:
        for item in report['objects']:
            roles = ','.join(item['roles']) or 'unsupported'
            bits = item['x86_feature_1']
            ibt = 'declared' if bits and bits & 1 else 'unmarked'
            print(
                f"{item['path']}  {item['type']}  SHSTK {item['shstk']}  IBT {ibt}  ISA {item['isa_needed']:#x}  {roles}"
            )
            if item['needed']:
                print('    needs', ', '.join(item['needed']))
            if item.get('review'):
                print('    review', ', '.join(item['review']))
        for error in report['problems']:
            print(error, file=sys.stderr)
        print(
            f"{len(report['objects'])} ELF objects, {len(report['problems'])} issues. "
            "Static inventory only."
        )
    return int(bool(report['problems']))


if __name__ == '__main__':
    sys.exit(main())
