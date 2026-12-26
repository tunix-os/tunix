# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors
"""Compare identical native builds under a verified vCPU and helper placement."""

import json
import os
import re
import shutil
import subprocess
import tempfile
from collections import defaultdict
from statistics import median

from bootstrap import check_image, host_program
from sources import HOST, ROOT, TARGET


def prepare(base, work, env, jobs):
    from build import HOST_FLAGS, cargo_build, host_rg

    host = base / 'linux'
    host.mkdir(exist_ok=True)
    linux = dict(env, CARGO_TARGET_X86_64_UNKNOWN_LINUX_GNU_RUSTFLAGS=HOST_FLAGS)
    rg = host_rg(base, work, env, jobs)
    (host / 'rg').unlink(missing_ok=True)
    (host / 'rg').symlink_to(rg)
    cargo_build(
        host_program('RUST_HOST_CARGO', 'cargo'),
        ROOT / 'tests/rust/async',
        work / 'apps',
        jobs,
        dict(os.environ, **linux),
        HOST,
        work / 'src/.cargo/config.toml',
    )
    shutil.copy2(work / 'apps' / HOST / 'release/rust-benchmark', host / 'benchmark')
    binary = base / 'probes/usr/bin/rust-benchmark'
    shutil.copy2(work / 'apps' / TARGET / 'release/rust-benchmark', binary)
    binary.chmod(0o755)
    check_image(binary)


def pinning(pins, helpers):
    import qemu_affinity as affinity

    topology = affinity.host_topology()
    if not pins and not helpers:
        choice = affinity.plan(topology, 2, 1)
        pins, helpers = choice['vcpu_cpus'], choice['helper_cpus']
    if not pins or not helpers:
        raise ValueError('specify both vCPU and helper masks or neither')
    affinity.validate_pins(pins, helpers, topology)
    return ','.join(map(str, pins)), ','.join(map(str, helpers))


def measure_host(base, out, cpus, jobs):
    native = base / 'linux'
    with tempfile.TemporaryDirectory(dir=out) as tmp:
        # Only the explicitly Linux-targeted binaries are ever run here.
        env = dict(os.environ, TUNIX_BUILD_JOBS=str(jobs), HOME=tmp)
        with (out / 'linux.txt').open('w') as log:
            subprocess.run(
                ['taskset', '-c', cpus, native / 'benchmark', native / 'rg'],
                cwd=tmp,
                env=env,
                stdout=log,
                check=True,
            )


def results(file):
    data = defaultdict(list)
    for row in file.read_text().splitlines():
        match = re.fullmatch(r'rust timing (\w+) jobs=(\d+) sample=(\d+) units=(\d+) ns=(\d+)', row)
        if not match:
            raise ValueError(f'bad Rust timing row from {file}: {row}')
        case, jobs, sample, units, ns = match.groups()
        key = (case, int(jobs), int(units))
        if int(sample) != len(data[key]) + 1:
            raise ValueError('missing samples: ' + row)
        data[key].append(int(ns))
    if not data or any(len(group) != 7 for group in data.values()):
        raise ValueError(f'incomplete Rust trial in {file}')
    return data


def compare(out):
    linux = results(out / 'linux.txt')
    (guest,) = out.glob('*.rust.txt')
    tunix = results(guest)
    if linux.keys() != tunix.keys():
        raise ValueError('mismatched Rust workloads')
    report = []
    print('Median elapsed milliseconds (seven measured runs, one warmup)')
    print('case     jobs    Linux    Tunix   ratio')
    for key in linux:
        case, jobs, units = key
        a, b = median(linux[key]), median(tunix[key])
        report.append(dict(case=case, jobs=jobs, units=units, linux_ns=a, tunix_ns=b, ratio=b / a))
        print(f'{case:8} {jobs:4} {a / 1e6:8.3f} {b / 1e6:8.3f} {b / a:6.2f}')
    (out / 'summary.json').write_text(json.dumps(report, indent=2) + '\n')
