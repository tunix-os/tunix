# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Reproducible candidate sets. Only a successful VM run is evidence."""

import argparse
import hashlib
import json
import subprocess
from pathlib import Path

from archives import FIXTURES, digest, wheels
from runtime import INTERPRETER, PYTHON, verify


def measurement(program, images):
    """Same unambiguous byte stream as confinement::Measurement."""
    state = hashlib.sha256(b'Tunix Linux DSO qualification v1\0')
    names = sorted(name for name, image in images.items() if image['kind'] == 'dso')
    for name in [program, INTERPRETER, *names]:
        state.update(name.encode() + b'\0')
        state.update(bytes.fromhex(images[name]['sha256']))
    return state.hexdigest()


def stage_candidates(root, work, qualifier, runtime):
    archives = wheels(work / 'downloads', root / 'wheels')
    files = [work / 'downloads' / name for name in archives]
    images = runtime['images']
    program = '/usr/bin/' + PYTHON
    files += [root / name[1:] for name in images]
    result = subprocess.run(
        [qualifier, 'check', '--json', *files], stdout=subprocess.PIPE, check=False
    )
    if result.returncode not in (0, 1):
        raise ValueError('could not check wheel dependencies')
    inventory = json.loads(result.stdout)
    expected = set()
    candidates = {}
    for item in inventory['objects']:
        source = item.pop('path')
        if '.whl!' not in source:
            continue
        wheel, member = source.split('!', 1)
        name = '/wheels/' + member
        if (
            item['roles'] != ['library']
            or name in images
            or name in candidates
            or Path(wheel).name not in archives
            or any(ch.isspace() for ch in member)
        ):
            raise ValueError('invalid wheel library: ' + name)
        if item['shstk'] == 'unmarked':
            expected.add(source + ': no SHSTK declaration')
        candidates[name] = dict(kind='dso', source=Path(wheel).name, **item)
    if not expected or set(inventory['problems']) != expected:
        raise ValueError(f"failed dependency checks: {set(inventory['problems']) - expected}")
    (root / 'etc/linux-run.d/wheels.list').write_text(
        ''.join(f'dso {name}\n' for name in sorted(candidates))
    )
    images.update(candidates)
    digest = measurement(program, images)
    return dict(
        revision=1,
        program=program,
        wheels=archives,
        measurement=digest,
        libraries=sorted(candidates),
        status='candidate',
    )


def review(work, path):
    """Cross-check local test artifacts, never publish a machine approval.

    Treat the build directory as a trusted input. Hashes catch stale or
    accidentally mixed generations. They do not authenticate a test runner.
    """
    from uapi import DISPATCH

    if not path.name.endswith('.wheels.json'):
        raise ValueError('expected the Tunix .wheels.json report')
    base = path.with_suffix('')
    reference = work / 'linux.json'
    linux = json.loads(reference.read_bytes())
    tunix = json.loads(path.read_bytes())
    runtime = verify(work / 'root')
    inputs = linux['inputs']
    case = runtime.get('qualification')
    if not case or case['revision'] != 1 or case['status'] != 'candidate':
        raise ValueError('stage the tested runtime with LX_WHEELS=1')
    if (
        linux['format'] != 1
        or linux['reference'] != 'linux-x86_64'
        or tunix['status'] != 'passed'
        or tunix['runtime'] != digest(work / 'runtime.json')
        or tunix['serial'] != digest(base.with_suffix('.serial'))
        or tunix['artifacts'] != digest(base.with_suffix('.hashes.json'))
        or linux['serial'] != digest(work / 'linux.log')
        or linux['syscall_report_sha256'] != digest(work / 'syscalls.json')
    ):
        raise ValueError('stale or incomplete VM evidence')
    checker = runtime['checker']
    if (
        inputs['checker'] != checker
        or tunix['checker'] != checker
        or digest(work / 'lx-elf') != checker['lx-elf']
        or digest(work / 'lxqualify') != checker['lxqualify']
        or digest(DISPATCH) != inputs['dispatch']
        or digest(Path(__file__).with_name('linux_guest.py')) != inputs['runner']
    ):
        raise ValueError('checker or worker ABI changed')
    program = '/usr/bin/' + PYTHON
    images = runtime['images']
    closure = {
        name: dict(sha256=row['sha256'], shstk=row['shstk'], properties=row['x86_feature_1'])
        for name, row in images.items()
        if row['kind'] != 'exec' or name == program
    }
    if (
        case['program'] != program
        or case['measurement'] != measurement(program, images)
        or any(tunix[key] != value for key, value in case.items() if key != 'status')
        or inputs['wheels'] != case['wheels']
        or closure != tunix['images']
        or digest(FIXTURES / 'workload.py') != tunix['workload']
        or inputs['files']['/workload.py'] != tunix['workload']
    ):
        raise ValueError('qualification does not cover this execution graph')
    for name, expected in case['wheels'].items():
        if Path(name).name != name or digest(work / 'downloads' / name) != expected:
            raise ValueError('wheel archive identity changed')
    baseline, result = linux['result'], tunix['result']
    candidates = set(case['libraries'])
    mapped = set(result['images'])
    if (
        baseline['startup']['runtime'] != 'locked'
        or min(baseline['threads'], result['threads']) < 2
        or baseline['python'] != result['python']
        or baseline['glibc'] != result['glibc']
        or baseline['tunables'] != result['tunables']
        or not result['kernel'].endswith('-tunix')
        or not mapped <= closure.keys()
        or candidates != set(inputs['wheel_elf'])
        or candidates != {name for name in mapped if name.startswith('/wheels/')}
    ):
        raise ValueError('insufficient or mismatched execution coverage')
    # glibc and the interpreter differ by design. Python and the upstream
    # modules must have identical bytes and unchanged GNU property bits.
    for name in candidates | {program}:
        origin = baseline['mapped_elf'][name]
        if (
            name not in mapped
            or inputs['files'][name] != images[name]['sha256']
            or any(origin[key] != images[name][key] for key in ('shstk', 'x86_feature_1'))
        ):
            raise ValueError('different or untested image: ' + name)
    return dict(
        revision=1,
        status='tested',
        measurement=case['measurement'],
        checker=checker,
        linux=digest(reference),
        tunix=digest(path),
        runtime=tunix['runtime'],
        wheels=case['wheels'],
        libraries=len(candidates),
        workload=tunix['workload'],
    )


def review_command(work, arguments):
    parser = argparse.ArgumentParser(
        prog='lxqualify verify',
        description='Check paired KVM evidence and the staged runtime. Does not grant approval.',
    )
    parser.add_argument(
        'proof', type=Path, help='Tunix .wheels.json with adjacent serial and hashes'
    )
    parser.add_argument('--json', action='store_true')
    args = parser.parse_args(arguments)
    try:
        evidence = review(work, args.proof)
    except (ValueError, KeyError, OSError, TypeError) as error:
        parser.error(str(error))
    if args.json:
        print(json.dumps(evidence, sort_keys=True, indent=2))
    else:
        print(
            f"Matched {evidence['libraries']} libraries on Linux and Tunix. "
            "Local test evidence only. No approval issued."
        )
        print("Execution graph SHA-256", evidence['measurement'])
