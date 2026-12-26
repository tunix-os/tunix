#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Reference execution only. A Linux guest result cannot grant Tunix admission."""

import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import sys
import tempfile

import uapi
from archives import digest, pinned, wheels

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))
from storage_linux import initramfs

FIXTURES = Path(__file__).resolve().parents[2] / 'tests/lx'
# Low two GNU_PROPERTY_X86_FEATURE_1_AND bits. An IBT-only main and a
# main with neither feature may exercise different glibc startup paths.
PROBES = {'runtime': 3, 'runtime-unmarked': 0, 'runtime-branch': 1, 'plugin.so': 0}


def wheel_inventory(work, hashes, installed):
    """Bind the ELF inventory to the actual files copied into the guest."""
    paths = [work / 'downloads' / name for name in hashes]
    probes = {str(work / name): name for name in PROBES}
    check = json.loads(
        subprocess.check_output([work / 'lxqualify', 'inspect', '--json', *probes, *paths])
    )
    if any(check['files'][str(path)] != hashes[path.name] for path in paths):
        raise ValueError('wheel changed during preparation')
    objects = {}
    for item in check['objects']:
        if item['path'] in probes:
            name = '/' + probes[item['path']]
        else:
            name = '/wheels/' + item['path'].rsplit('.whl!', 1)[1]
        if name in objects or installed.get(name) != item['sha256']:
            raise ValueError('unmatched object ' + name)
        objects[name] = dict(shstk=item['shstk'], x86_feature_1=item['x86_feature_1'])
    if any(
        ((objects.pop('/' + name)['x86_feature_1'] or 0) & 3) != expected
        for name, expected in PROBES.items()
    ):
        raise ValueError('unexpected SHSTK declaration on a Linux reference probe')
    return objects, check['checker']


def observed_inventory(work, installed, inventory, names):
    """Check the loader, Python, distribution DSOs and loaded wheel members."""
    paths = {str(installed / name[1:]): name for name in names}
    observed = json.loads(
        subprocess.check_output([work / 'lxqualify', 'inspect', '--json', *paths])
    )
    if observed['checker'] != inventory['checker']:
        raise ValueError('ELF checker changed during the run')
    states = {}
    for obj in observed['objects']:
        name = paths[obj['path']]
        if obj['sha256'] != inventory['files'][name]:
            raise ValueError('changed runtime input ' + name)
        states[name] = dict(shstk=obj['shstk'], x86_feature_1=obj['x86_feature_1'])
    if set(states) != set(names):
        raise ValueError('incomplete runtime inventory')
    return states


def library_files(programs, private):
    # Resolve trusted distribution files without invoking any candidate ELF.
    # The isolated guest has no ld.so.cache. Use one canonical search path.
    directory = Path('/usr/lib/x86_64-linux-gnu')
    result = {'lib64/ld-linux-x86-64.so.2': Path('/lib64/ld-linux-x86-64.so.2')}
    pending = [*programs, *private.values()]
    while pending:
        path = pending.pop()
        data = subprocess.check_output(
            ['readelf', '-Wd', path], env=dict(os.environ, LC_ALL='C'), text=True
        )
        for name in re.findall(r'\(NEEDED\).*?\[([^\]]+)\]', data):
            if '/' in name:
                raise ValueError('unexpected library name ' + name)
            if name in private:
                continue
            target = 'lib/x86_64-linux-gnu/' + name
            if target not in result:
                result[target] = directory / name
                pending.append(directory / name)
    return result


def prepare(work, args):
    wheel_root = work / 'wheels'
    hashes = wheels(args.work / 'downloads', wheel_root)
    files = {name: args.work / name for name in PROBES}
    files.update(
        {
            'usr/bin/strace': Path('/usr/bin/strace'),
            'workload.py': FIXTURES / 'workload.py',
            'usr/bin/python3.13': args.python,
        }
    )
    stdlib = args.python.parent.parent / 'lib/python3.13'
    for path in stdlib.rglob('*'):
        if path.is_file() and path.suffix in ('.py', '.so') and 'site-packages' not in path.parts:
            files['usr/lib/python3.13/' + str(path.relative_to(stdlib))] = path
    private = {path.name: path for path in wheel_root.rglob('*.so*') if path.is_file()}
    files.update(
        library_files(
            [
                args.python,
                files['usr/bin/strace'],
                *(files[p] for p in PROBES),
                *stdlib.glob('lib-dynload/*.so'),
            ],
            private,
        )
    )
    for path in wheel_root.rglob('*'):
        if path.is_file():
            files['wheels/' + str(path.relative_to(wheel_root))] = path
    # The guest receives no host disk, network or writable host share. Run
    # workload code as an ordinary UID with no new privileges. Trace a second
    # run after the UID drop so tracing cannot affect the main CET result.
    commands = """
ulimit -c 0
export GLIBC_TUNABLES=glibc.cpu.hwcaps=SHSTK:glibc.cpu.x86_shstk=on
export OPENBLAS_NUM_THREADS=2
for probe in runtime runtime-unmarked runtime-branch; do
    if setpriv --nnp /$probe; then
        echo "LX main $probe locked"
    else
        status=$?
        [ "$status" = 63 ] && [ "$probe" != runtime ] || exit 1
        echo "LX main $probe inactive-before-main"
    fi
done
ordinary() {
    setpriv --nnp /usr/bin/python3.13 -I -S -B -c 'import os,sys
os.setgroups([])
os.setgid(65534)
os.setuid(65534)
os.execv(sys.argv[1],sys.argv[1:])' "$@"
}
ordinary /usr/bin/python3.13 -I -S -B /workload.py
echo 'LX trace start'
ordinary /usr/bin/strace -f -qq -c /usr/bin/python3.13 -I -S -B /workload.py >/tmp/traced
echo 'LX trace end'
echo 'LX reference complete'
poweroff -f
"""
    archive = initramfs(
        work, args.kernel, commands, files=[(p, n) for n, p in files.items()], drivers=('8250',)
    )
    installed = work / 'initroot'
    inputs = {'/' + name: digest(installed / name) for name in sorted(files)}
    objects, checker = wheel_inventory(args.work, hashes, inputs)
    return archive, dict(
        wheels=hashes,
        kernel=digest(args.kernel),
        files=inputs,
        wheel_elf=objects,
        checker=checker,
        runner=digest(Path(__file__)),
        tracer=digest(Path(uapi.__file__)),
        dispatch=digest(uapi.DISPATCH),
    )


def run(work, arguments):
    parser = argparse.ArgumentParser(prog='lxqualify test', description=__doc__)
    parser.add_argument(
        '--qemu',
        type=Path,
        default=FIXTURES.parents[1] / 'build/tools/qemu-build/qemu-system-x86_64',
    )
    parser.add_argument('--kernel', type=Path, default=Path('/boot/vmlinuz-' + os.uname().release))
    parser.add_argument('--python', type=Path, default=Path('/usr/bin/python3.13'))
    args = parser.parse_args(arguments)
    args.work = work.resolve()
    if any(not (work / fixture).is_file() for fixture in PROBES):
        parser.error('run make test-lx-linux to prepare the Linux reference fixtures')
    cache = args.work / 'downloads'
    cache.mkdir(exist_ok=True)
    calls = uapi.inventory(pinned(cache / 'syscall_64-v6.18.tbl', uapi.TABLE, uapi.SHA256))
    log = args.work / 'linux.log'
    report = args.work / 'linux.json'
    summary = args.work / 'syscalls.json'
    report.unlink(missing_ok=True)
    summary.unlink(missing_ok=True)
    with tempfile.TemporaryDirectory(dir=args.work) as tmp:
        archive, inventory = prepare(Path(tmp), args)
        cmd = [
            args.qemu,
            '-machine',
            'q35',
            '-accel',
            'kvm',
            '-cpu',
            'host,migratable=off',
            '-smp',
            '2',
            '-m',
            '8G',
            '-nodefaults',
            '-no-reboot',
            '-nic',
            'none',
            '-display',
            'none',
            '-monitor',
            'none',
            '-kernel',
            args.kernel,
            '-initrd',
            archive,
            '-serial',
            'stdio',
            '-append',
            'console=ttyS0 rdinit=/init panic=-1',
        ]
        with log.open('wb') as out:
            subprocess.run(cmd, stdout=out, stderr=subprocess.STDOUT, check=True, timeout=90)
        lines = log.read_text(errors='replace').splitlines()
        runs = [line.removeprefix('LX wheels ') for line in lines if line.startswith('LX wheels ')]
        starts = dict(line.split()[2:] for line in lines if line.startswith('LX main '))
        if (
            'LX reference complete' not in lines
            or len(runs) != 1
            or set(starts) != PROBES.keys() - {'plugin.so'}
            or starts['runtime'] != 'locked'
            or set(starts.values()) - {'locked', 'inactive-before-main'}
            or lines.count('LX runtime passed') != list(starts.values()).count('locked')
        ):
            raise SystemExit(f'Linux SHSTK workload failed, see {log}')
        result = json.loads(runs[0])
        result['probe_feature_bits'] = PROBES
        result['startup'] = starts
        if result['threads'] < 2 or not set(result['images']).issubset(inventory['files']):
            raise SystemExit(f'Unexpected workload or image set, see {log}')
        observed = sorted(name for name in result['images'] if name.startswith('/wheels/'))
        if set(observed) != set(inventory['wheel_elf']):
            raise SystemExit('executed wheel code differs from the ELF inventory')
        result['mapped_elf'] = observed_inventory(
            args.work, Path(tmp) / 'initroot', inventory, result.pop('images')
        )
        stats = uapi.trace(
            calls, lines[lines.index('LX trace start') + 1 : lines.index('LX trace end')]
        )
        summary.write_text(json.dumps(stats, sort_keys=True, indent=2) + '\n')
        report.write_text(
            json.dumps(
                dict(
                    format=1,
                    reference='linux-x86_64',
                    inputs=inventory,
                    serial=digest(log),
                    result=result,
                    syscall_report_sha256=digest(summary),
                ),
                sort_keys=True,
                indent=2,
            )
            + '\n'
        )
        print('Linux startup controls:', ', '.join(f'{k}={v}' for k, v in starts.items()))
        print(
            f"Linux KVM Python passed, SHSTK locked, {result['threads']} threads observed, "
            f"{len(observed)} of {len(inventory['wheel_elf'])} wheel ELFs mapped. See {report}"
        )
        used = [c for c in calls if c.get('observed')]
        gaps = [c['name'] for c in used if c['dispatch'] == 'unavailable']
        print(
            f"Linux observed {len(used)} syscall numbers. No worker handler for {len(gaps)} "
            f"of them. Argument subsets still apply. See {summary}"
        )
