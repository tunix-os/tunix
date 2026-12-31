#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Compare an LTO control and an optimized candidate in a single production VM."""

import argparse
import json
import os
from pathlib import Path
import re
import shutil
from statistics import median
import subprocess
import sys
import tempfile

sys.path.insert(0, str(Path(__file__).resolve().parents[2] / 'tools'))
import feedback
import pgo_guest
import port_training

ROOT = Path(__file__).resolve().parents[2]


def sqlite(args, programs):
    """Use the CLI and the corresponding static archive from each split group."""
    source = Path(__file__).with_name('sqlite-holdout.c')
    for tag, build in [('a', args.baseline), ('b', args.candidate)]:
        packages = build.resolve() / 'packages'
        library = packages / 'libsqlite3-dev/root/usr'
        manifest = json.loads((packages / 'sqlite3/manifest.json').read_bytes())
        dev = json.loads((packages / 'libsqlite3-dev/manifest.json').read_bytes())
        if (manifest['outputs']['libsqlite3-dev'] != dev['build_key']
                or '-flto' not in manifest['profile']['flags']
                or dev.get('optimization') != manifest.get('optimization')):
            raise ValueError('expected matching LTO CLI and static library')
        if bool(manifest.get('optimization', {}).get('pgo')) != (tag == 'b'):
            raise ValueError('need both LTO and profiled SQLite packages. '
                             'Use port-train and port-sample with PORT=sqlite')
        identity = manifest['source_key'], manifest['profile'], manifest['features']
        if tag == 'a':
            control = identity
        elif control != identity:
            raise ValueError('different SQLite release, SDK flags or features')
        shutil.copy2(packages / 'sqlite3/root/usr/bin/sqlite3', programs / ('sqlite3-' + tag))
        subprocess.run([args.vm / 'sdk/bin/x86_64-unknown-tunix-cc', '-O2',
                        '-I' + str(library / 'include'), source, library / 'lib/libsqlite3.a',
                        '-o', programs / ('library-' + tag)], check=True, close_fds=False)
    return ('upsert', 'sum'), """
    "library-$1" "$1"
    # One independent statement means a single wall-clock result.
    "sqlite3-$1" -bail -batch :memory: <<'SQL'
.timer on
WITH RECURSIVE doc(x) AS (SELECT 1 UNION ALL SELECT x+1 FROM doc WHERE x<300000),
 ranked AS (SELECT row_number() OVER (ORDER BY (x*73)%300000) AS n FROM doc)
 SELECT sum(n) FROM ranked;
SQL
"""


def libc(args, programs, work):
    """Keep all instrumentation in private functions called from a native program."""
    cc = shutil.which(args.cc)
    gcov = port_training.training_tools(cc)
    machine = subprocess.check_output([cc, '-dumpmachine'], text=True).strip()
    if machine != 'x86_64-unknown-tunix':
        raise ValueError('expected the Tunix cross compiler')
    (work / 'sysroot').symlink_to(args.vm.resolve() / 'sdk/sysroot')
    src = ROOT / 'userspace/libc/upstream/musl'
    common = [cc, '--sysroot=' + str(work / 'sysroot'), '-O2', '-Wall', '-fPIE',
              '-fno-stack-protector', '-fstack-clash-protection', '-fcf-protection=return',
              '-Dqsort=opt_sort', '-Dqsort_r=opt_sort_r', '-Dfnmatch=opt_match']

    def compile_in_work(flags):
        subprocess.run([*common, *flags], cwd=work, close_fds=False, check=True)

    # Keep caller code identical and opaque to both optimizers. The real
    # libc supplies the allocator, clock and compiler runtime in both links.
    compile_in_work(['-fno-lto', '-c', Path(__file__).with_name('libc-holdout.c'), '-o', 'caller.o'])

    def link(program, options):
        flags = ['-ffreestanding', '-flto=jobserver', '-fno-fat-lto-objects', *options['flags']]
        objects = ['caller.o']
        for source in ('sort/qsort.c', 'sort/qsort_nr.c', 'pattern/fnmatch.c'):
            obj = Path(source).with_suffix('.o').name
            compile_in_work([*flags, '-Wno-parentheses', '-Wno-sign-compare', '-include',
                             src / 'compat.h', '-c', src / source, '-o', obj])
            objects.append(obj)
        compile_in_work([*flags, *objects, *options['link'], '-o', program])

    tools = {'CROSS_CC': {'path': cc}}
    train = work / 'train'
    (train / 'usr/bin').mkdir(parents=True)
    link(train / 'usr/bin/libc-train', feedback.options(work, work, tools, 'gnu'))
    counters = work / 'counters'
    pgo_guest.run(args.vm, train, 'libc-train training', args.output / 'train',
                  profiles=counters, gcov=gcov, vendor=args.vendor, cpus=2)
    link(programs / 'libc-a', dict(flags=[], link=[]))
    with feedback.consumption(counters):
        options = feedback.options(work, work, tools, 'gnu', counters)
        options['flags'].append('-Werror=missing-profile')
        link(programs / 'libc-b', options)
    return ('permuted', 'sorted', 'reversed', 'names'), '"libc-$1" "$1"'


# Warm each variant, then reverse their order within every measured pair.
PAIRS = """
for trial in warm measured measured measured; do
    for variant in a b b a; do
        echo "holdout $variant $trial"
        run_trial "$variant"
    done
done
"""


def timings(text, metrics, sql):
    samples = {metric: {'a': [], 'b': []} for metric in metrics}
    if sql:
        samples['cli'] = {'a': [], 'b': []}
    parts = re.split('holdout ([ab]) measured', text)
    if ''.join(parts[1::2]) != 'abba' * 3:
        raise ValueError('incomplete comparison')
    for tag, block in zip(parts[1::2], parts[2::2]):
        for metric in metrics:
            duration = re.findall(r'holdout ' + tag + ' ' + metric + r' (\d+)', block)
            if len(duration) != 1 or not int(duration[0]):
                raise ValueError('missing or ambiguous library timing for ' + metric)
            samples[metric][tag].append(int(duration[0]) / 1e6)
        if sql:
            match = re.search(r'45000150000\s+Run Time: real ([0-9.]+)', block)
            if not match or float(match[1]) <= 0:
                raise ValueError('missing SQLite wall time or unexpected query result')
            samples['cli'][tag].append(1000 * float(match[1]))
    return samples


def compare(args):
    args.output = args.output.resolve()
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.output) as temp:
        work = Path(temp)
        overlay = work / 'overlay'
        programs = overlay / 'usr/bin'
        programs.mkdir(parents=True)
        sql = args.suite == 'sqlite'
        metrics, body = sqlite(args, programs) if sql else libc(args, programs, work)
        feedback.check_release(overlay)
        script = 'run_trial() {\n' + body + '\n}\n' + PAIRS
        pgo_guest.run(args.vm, overlay, script, args.output, cpus=2,
                      vendor=args.vendor, benchmark=True)
    # A previous invocation can have left the other IOMMU's serial log here.
    serial = args.output / f'bios-{args.vendor}-root-shell-one-disk.serial'
    samples = timings(serial.read_text(errors='replace'), metrics, sql)
    (args.output / 'samples-ms.json').write_text(json.dumps(samples, indent=2) + '\n')
    for name, times in samples.items():
        a, b = median(times['a']), median(times['b'])
        print(f'{name} median ms {a:.2f} -> {b:.2f} ({100*(b/a - 1):+.2f}%)')


if __name__ == '__main__':
    # Both overlays merge /usr/bin with the image's existing 0755 directory.
    os.umask(0o022)
    parser = argparse.ArgumentParser(description=__doc__)
    suites = parser.add_subparsers(dest='suite', required=True)
    db = suites.add_parser('sqlite')
    for option in ('baseline', 'candidate'):
        db.add_argument('--' + option, required=True, type=Path)
    runtime = suites.add_parser('libc')
    runtime.add_argument('--cc', required=True)
    for suite in (db, runtime):
        suite.add_argument('--vm', required=True, type=Path)
        suite.add_argument('--output', required=True, type=Path)
        suite.add_argument('--vendor', choices=('amd', 'intel'), required=True)
    compare(parser.parse_args())
