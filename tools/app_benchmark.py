# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Qualify and measure packaged application workloads in a disposable Tunix guest."""
import argparse
import os
from pathlib import Path
import platform
import re
import shlex
import statistics
import subprocess
import sys
import tempfile

from httpget_fixture import guest_command
from qemu_affinity import cpu_list, host_topology, plan
import root_image

PACKAGES = ('openssl', 'c-ray', 'coremark', '7zip', 'stockfish')
STOCKFISH_BENCH_NODES = 2497913
# Single sample per pixel bypasses C-Ray's libc-dependent rand() jitter.
SCENE = '/usr/share/c-ray/scene'
# Reference image from the pinned release and the same FP compiler flags.
RENDER_SHA256 = 'f4261abfe8da50696d43e7f709702811947ff952aecc3dbcd78e69e51d05c598'


def interbench_result(output, work, load, realtime):
    unit = 'us' if realtime else 'ms'
    number = r'(\d+(?:\.\d+)?(?:[eE][+-]?\d+)?)'
    row = re.search(rf'^{load}[ \t]+{number}[ \t]+\+/-[ \t]+{number}'
                    rf'[ \t]+{number}[ \t]+{number}[ \t]+{number}[ \t]*\r?$',
                    output, re.MULTILINE)
    header = f'Benchmarking simulated cpu of {work} '
    if realtime:
        header += 'real time '
    if (not row or header + 'in the presence of simulated' not in output or
            f'Latency +/- SD ({unit})' not in output or
            'Unable to get SCHED_FIFO' in output or
            'Creating file for read load' in output or
            any(not 0 <= float(value) <= 100 for value in row.groups()[3:])):
        raise RuntimeError('interbench did not produce a qualified result:\n' + output)
    return dict(zip((f'mean_{unit}', f'sd_{unit}', f'max_{unit}', 'cpu_pct', 'deadlines_pct'),
                    row.groups(), strict=True))


def workloads(package, scene, worker_counts):
    for workers in worker_counts:
        if package == 'openssl':
            for algorithm in ('aes-128-gcm', 'chacha20-poly1305', 'sha256'):
                command = ['openssl', 'speed', '-elapsed', '-mr', '-seconds', '3',
                           '-bytes', '16384', '-evp', algorithm]
                if workers > 1:
                    command += ['-multi', str(workers)]
                yield f'openssl {algorithm} workers={workers}', command, r'^\+F:[^:\n]+:[^:\n]+:(\d+(?:\.\d+)?)'
        elif package == 'c-ray':
            command = ['c-ray-mt', '-s', '3840x2160', '-r', '1', '-t', str(workers),
                       '-i', scene, '-o', '/dev/null']
            yield f'c-ray workers={workers}', command, r'Rendering took: .*?\(([1-9]\d*) milliseconds\)'
        elif package == 'coremark':
            command = ['coremark', f'M{workers}', '0', '0', '0x66', '0', '7', '2000']
            yield f'coremark workers={workers}', command, r'^CoreMark 1\.0\s*: ([1-9]\d*(?:\.\d+)?)'
        elif package == '7zip':
            command = ['7zz', 'b', '1', f'-mmt{workers}', '-md22']
            yield (f'7zip workers={workers}', command,
                   r'^22:[ \t]+(?P<compress>\d+)(?:[ \t]+\d+){3}[ \t]+\|[ \t]+(?P<decompress>\d+)')
        elif package == 'stockfish':
            command = ['stockfish', 'speedtest', str(workers), '128', '6']
            yield f'stockfish workers={workers}', command, r'^Nodes/second[ \t]*:[ \t]*([1-9]\d*)'
        elif package == 'interbench':
            for work, load, realtime in (('Video', 'None', False), ('Video', 'Burn', False),
                                          ('X', 'Burn', False), ('Audio', 'Burn', True)):
                command = ['interbench', '-c', '-t', '10', '-L', str(workers),
                           '-W', work, '-w', load]
                if realtime:
                    command.append('-r')
                title = f'interbench {work}/{load} workers={workers}'
                yield (title, command, lambda output, w=work, l=load, rt=realtime:
                       interbench_result(output, w, l, rt))


def record(output, expected):
    if callable(expected):
        return expected(output)
    match = re.search(expected, output, re.MULTILINE)
    if not match or any(float(value) <= 0 for value in match.groups()):
        raise RuntimeError('benchmark did not produce a valid result:\n' + output)
    return match.groupdict() or {'': match[1]}


def suite(packages, scene, workers):
    return [case for package in packages for case in workloads(package, scene, workers)]


def measure(cases, samples, run):
    results = {}
    for sample in range(1, samples + 1):
        outputs = run(cases)
        for (title, _, expected), output in zip(cases, outputs, strict=True):
            for metric, value in record(output, expected).items():
                label = f'{title} {metric}' if metric else title
                results.setdefault(label, []).append(float(value))
            print(f'Sample {sample} | {title}\n{output.strip()}', flush=True)
    for title, values in results.items():
        print(f'{title}: median={statistics.median(values):.3f} '
              f'min={min(values):.3f} max={max(values):.3f}', flush=True)


def guest_script(work, packages, workers, thp=None):
    check = work / 'check'
    lines = ['set -e']
    if thp is not None:
        lines.append(f'sysctl vm.thp.enabled={thp}')
    if 'c-ray' in packages:
        for smoke_workers in (1, 2):
            lines.extend((f'c-ray-mt -s 96x64 -r 1 -t {smoke_workers} -i {SCENE} -o /tmp/c-ray.ppm',
                          'openssl dgst -sha256 /tmp/c-ray.ppm'))
        lines.append('rm /tmp/c-ray.ppm')
    if 'openssl' in packages:
        lines.append('openssl version -a')
    if '7zip' in packages:
        lines.extend(('mkdir /tmp/7zip-check', 'cd /tmp/7zip-check',
                      'printf "Tunix archive round trip\\n" > original',
                      '7zz a check.7z original', '7zz t check.7z',
                      '7zz x -so check.7z original > extracted',
                      'test "$(cat original)" = "$(cat extracted)"',
                      'cd /', 'rm -r /tmp/7zip-check'))
    if 'stockfish' in packages:
        lines.extend(('stockfish bench 16 1 13 >/tmp/sf-check 2>&1',
                      'grep "Nodes searched" /tmp/sf-check', 'rm /tmp/sf-check'))
    check.write_text('\n'.join([*lines, 'echo "app benchmark checks passed"']) + '\n')
    measure = work / 'measure'
    lines = ['set -e']
    if 'interbench' in packages:
        lines.extend(('mkdir -p /tmp/interbench', 'cd /tmp/interbench'))
    for _, command, _ in suite(packages, SCENE, workers):
        lines.extend(('echo "app benchmark case"', shlex.join(command)))
    measure.write_text('\n'.join([*lines, 'echo "app benchmark sample passed"']) + '\n')
    return [(check, 'tmp/app-check'), (measure, 'tmp/app-measure')]


def exercise(qmp, serial, packages, samples, workers):
    output = guest_command(qmp, serial, 'sh /tmp/app-check', 'app benchmark checks passed')
    if 'c-ray' in packages:
        hashes = re.findall(r'^SHA2-256\(/tmp/c-ray.ppm\)= (\w+)\s*$', output, re.MULTILINE)
        if hashes != [RENDER_SHA256] * 2:
            raise RuntimeError('C-Ray reference render differs:\n' + output)
    if 'stockfish' in packages:
        nodes = re.search(r'^Nodes searched[ \t]*:[ \t]*(\d+)', output, re.MULTILINE)
        if not nodes or int(nodes[1]) != STOCKFISH_BENCH_NODES:
            raise RuntimeError('Stockfish fixed-depth node count differs:\n' + output)
    print(output.strip(), flush=True)

    def run(cases):
        output = guest_command(qmp, serial, 'sh /tmp/app-measure',
                               '\napp benchmark sample passed\r\n',
                               timeout=max(300, len(cases) * 90))
        return re.split(r'(?m)^app benchmark case\r*\n', output)[1:]

    measure(suite(packages, SCENE, workers), samples, run)
    print('PASS: packaged application benchmarks', flush=True)


def native(args, packages):
    print(f'Native Linux reference | {platform.release()} | CPUs {args.vcpu_pins}', flush=True)

    def run(command, cwd=None):
        binary = args.native_bin.resolve() / command[0]
        return subprocess.run(['taskset', '-c', args.vcpu_pins, binary, *command[1:]],
                              stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
                              env=dict(os.environ, LC_ALL='C'), cwd=cwd, text=True, timeout=150,
                              check=True).stdout

    if 'openssl' in packages:
        print(run(['openssl', 'version', '-a']).strip(), flush=True)
    with tempfile.TemporaryDirectory(prefix='app-reference-') as tmp:
        # Interbench writes calibration and load files relative to its cwd.
        measure(suite(packages, args.scene.resolve() if args.scene else None, args.workers),
                args.samples, lambda cases: [run(command, tmp) for _, command, _ in cases])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', type=Path, default=Path('build/app-bench'))
    parser.add_argument('--package', choices=(*PACKAGES, 'interbench'), action='append')
    parser.add_argument('--native-bin', type=Path, help='directory of matching Linux builds')
    parser.add_argument('--scene', type=Path, help='pinned upstream C-Ray scene for Linux')
    parser.add_argument('--samples', type=int, default=1)
    parser.add_argument('--thp', type=int, choices=(0, 1, 2),
                        help='Set guest vm.thp.enabled before application checks')
    parser.add_argument('--vendor', choices=('amd', 'intel'), default='amd')
    parser.add_argument('--workers', type=cpu_list, default=[1, 2],
                        help='benchmark worker counts, for example 1,2,4,8,16,24')
    placement = parser.add_mutually_exclusive_group()
    placement.add_argument('--vcpu-pins', help='ordered host CPU list for vCPU placement')
    placement.add_argument('--smt-vcpus', type=int, help='use both SMT siblings across two LLCs')
    parser.add_argument('--helper-cpus', default='0,8,16,24')
    args = parser.parse_args()
    if args.samples < 1:
        parser.error('--samples must be positive')
    packages = args.package or PACKAGES
    topology = None
    if args.smt_vcpus is not None:
        try:
            layout = plan(host_topology(), args.smt_vcpus, 2, smt=True)
        except ValueError as error:
            parser.error(str(error))
        args.vcpu_pins = ','.join(map(str, layout['vcpu_cpus']))
        args.helper_cpus = ','.join(map(str, layout['helper_cpus']))
        topology = layout['topology']
        print(f"{topology} | vCPU pins {args.vcpu_pins} | helpers {args.helper_cpus}", flush=True)
    args.vcpu_pins = args.vcpu_pins or '1,2'
    pins = cpu_list(args.vcpu_pins)
    if any(not 1 <= workers <= len(pins) for workers in args.workers):
        parser.error('each worker count must fit the measured CPU set')
    if 'coremark' in packages and max(args.workers) > 32:
        parser.error('the packaged CoreMark supports at most 32 workers')
    if args.native_bin:
        if args.thp is not None:
            parser.error('--thp is a guest-only setting')
        if 'c-ray' in packages and not args.scene:
            parser.error('--native-bin requires --scene when running C-Ray')
        native(args, packages)
        return
    build = args.build_dir
    vm = build / 'app-bench-vm'
    subprocess.run(['make', 'disk', 'root-programs', 'check-gpr',
                    'BUILD_DIR=' + str(vm), 'ROOT_DISK=1', 'ROOT_TRANSPORT=ahci',
                    'AHCI_BOOT=1', 'ROOT_BOOT_TEST=0', 'BUSYBOX=1', 'BASH=0',
                    'LTO_DEFAULT=1', 'SELF_TESTS=0', 'SCHED_DEBUG=0', 'PERF_TESTS=0'],
                   check=True, close_fds=False)
    with tempfile.TemporaryDirectory(prefix='app-root-', dir=vm) as tmp:
        root = Path(tmp) / 'root.img'
        root_image.create(root, vm / 'userspace', 'busybox', login='autologin',
                          size_mb=512 if 'stockfish' in packages else 256, packages=build / 'ports-root',
                          fixture_files=guest_script(Path(tmp), packages, args.workers, args.thp))
        subprocess.run([sys.executable, 'tools/ahci_test.py', '--profile', 'root', '--shell',
                        '--shell-kind', 'busybox', '--one-disk', '--vendor', args.vendor,
                        '--executables', vm / 'userspace', '--root-source', root,
                        '--disk', vm / 'images/tunix.img', '--output', vm / 'results',
                        '--vcpu-pins', args.vcpu_pins, '--helper-cpus', args.helper_cpus,
                        '--app-bench-samples', str(args.samples),
                        '--app-bench-workers', ','.join(map(str, args.workers)),
                        '--build-cpus', str(len(pins)),
                        *(['--app-bench-topology', topology] if topology else []),
                        *[option for p in packages for option in ('--app-bench', p)]],
                       check=True)


if __name__ == '__main__':
    main()
