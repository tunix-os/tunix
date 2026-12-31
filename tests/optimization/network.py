#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Isolated network service and driver trial, with a profile-free control."""

import argparse
import json
import os
from pathlib import Path
import re
from statistics import median
import subprocess
import sys
import tempfile

# The two-vCPU fixture can alternate a fast and slow path on consecutive
# connections. Three destinations per pass flip their parity. Give each
# destination the same number of odd and even connections in both guests.
PASSES = 6
DESTINATIONS = ('discard', 'file', 'buffered')


def timings(serial):
    """Check the workload as well as the number of completed transfers."""
    totals = {name: [] for name in DESTINATIONS}
    rows = re.findall(r'httpget-stats bytes=67108864 elapsed_ns=(\d+) [^\r\n]*?'
                      r'buffer=(\d+) discard=(\d+)', serial.read_text(errors='replace'))
    if len(rows) != len(DESTINATIONS) * PASSES:
        raise ValueError('missing network measurements')
    for index, (ns, buffer, discard) in enumerate(rows):
        name = 'discard' if discard == '1' else 'file' if buffer == '0' else 'buffered'
        if name != DESTINATIONS[index % len(DESTINATIONS)] or int(ns) <= 0:
            raise ValueError('unexpected network measurement')
        totals[name].append(int(ns))
    return totals


def trial(args, phase, counters):
    root = args.root
    # Reuse one ordinary production build. GNU make's jobserver stays in
    # charge. Private flags and compiler profiles never reach other images.
    subprocess.run([args.make, '-f', 'Makefile', '-f', 'tests/optimization/network.mk',
                    'disk', 'root-programs', 'check-gpr', 'BUILD_DIR=' + os.path.relpath(root),
                    'OPT_PHASE=' + phase, 'OPT_COUNTERS=' + str(counters),
                    'TUNIX_CROSS_CC=' + args.cc, 'ROOT_DISK=1', 'ROOT_TRANSPORT=ahci',
                    'ROOT_BOOT_TEST=1', 'BUSYBOX=1', 'BASH=0', 'SELF_TESTS=0', 'SCHED_DEBUG=0',
                    'USER_LTO=1', 'KERNEL_LTO=1'], check=True, close_fds=False)
    output = root / phase
    training = phase == 'generate'
    # Benchmark 64 MiB via a discard sink, ordinary file I/O and buffered
    # file I/O. The shorter training run also covers DNS and HTTP errors.
    options = (['--httpget-size-mib', '4', '--collect-profiles', counters] if training else
               ['--httpget-size-mib', '64', '--httpget-profile', '--no-httpget-capture',
                '--httpget-passes', str(PASSES),
                '--vcpu-pins', args.cpus, '--helper-cpus', args.helpers])
    subprocess.run([sys.executable, '-B', 'tools/ahci_test.py', '--profile', 'root', '--shell',
                    '--shell-kind', 'busybox', '--one-disk', '--nic', '--httpget', '--httpget-nic',
                    'virtio', '--native-product', 'pgo', '--memory-mib', '8192', '--vendor', args.vendor,
                    '--disk', root / 'images/tunix.img', '--executables', root / 'userspace',
                    '--output', output, *options], check=True)
    if training:
        return
    return timings(output / f'bios-{args.vendor}-root-nic-shell-one-disk.serial')


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('root', type=Path)
    for flag in ('cc', 'cpus', 'helpers', 'vendor', 'make'):
        parser.add_argument('--' + flag, required=True)
    args = parser.parse_args()
    args.root.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=args.root) as directory:
        counters = Path(directory) / 'counters'
        trial(args, 'generate', counters)
        results = {phase: trial(args, phase, counters) for phase in ('use', 'baseline')}
    (args.root / 'elapsed-ns.json').write_text(json.dumps(results, indent=2) + '\n')
    for name, before in results['baseline'].items():
        after = results['use'][name]
        change = 100 * (sum(after) / sum(before) - 1)
        print(f'{name} median ms {median(before)/1e6:.2f} -> {median(after)/1e6:.2f}, '
              f'equal-volume elapsed time {change:+.2f}%')
