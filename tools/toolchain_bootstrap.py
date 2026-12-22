#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Run the native three-stage rebuild on its own persistent development disk."""
import argparse
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile
import time

from toolchain_guest_config import bootstrap_memory_mib, default_jobs
import root_image
import ports
import port_notices
import tpkg
from native_package_extract import recover
from smoke import LOCAL_QEMU, SGR
import pci_group_fixture
from iommu_test import qmp_commands
from terminal_fixture import Keyboard, has_shell_prompt


def monitor(process, serial, matched, timeout):
    """Stream compiler output to disk and retain only enough to recognize a milestone."""
    deadline = time.monotonic() + timeout
    window = ''
    while time.monotonic() < deadline:
        data = serial.read(65536)
        if data:
            window = (window + SGR.sub(b'', data).decode(errors='replace'))[-65536:]
            if '[panic]' in window:
                raise RuntimeError('kernel panic; see ' + serial.name)
            if matched(window):
                return window
        elif process.poll() is not None:
            raise RuntimeError('guest exited before milestone; see ' + serial.name)
        else:
            time.sleep(.2)
    raise TimeoutError('guest milestone timed out; see ' + serial.name)



def comparison_evidence(transcripts, source_record):
    for transcript in transcripts:
        source_seen = comparing = False
        with transcript.open('rb') as stream:
            for line in stream:
                line = line.strip()
                if line == source_record:
                    source_seen = True
                elif source_seen and line == b'Comparing stages 2 and 3':
                    comparing = True
                elif comparing and line == b'Comparison successful.':
                    return transcript
    raise RuntimeError('missing successful upstream comparison for the pinned source bundle')


def qualify_product(build, output, disk, sources, manager, comparison):
    # debugfs accepts an explicit offset. Only the staged tar is transferred
    # out of the offline partition; the 32 GiB disk stays in place.
    recover(str(disk) + '?offset=' + str(root_image.FIRST), 'ed', output / 'products')
    tree = output / 'products/ed'
    recipe = json.loads(Path('ports/ed/package.json').read_text())
    target = json.loads(Path('tools/tpkg-target.json').read_text())
    # The guest stages COPYING under usr/share/licenses/ed with its executable.
    notice = port_notices.collect(recipe, recipe['source'], tree, tree)
    port_notices.install(tree, recipe['name'], notice)
    static_runtime = ports.audit_payload(tree)
    manifest = dict(tpkg.identity(recipe), format='tpkg', version=tpkg.FORMAT, target=target,
                    files=ports.inventory(tree), runtime_dependencies=[], source=recipe['source'],
                    static_runtime=(ports.Ports(build).sdk_inputs()['static_runtime'] if static_runtime else None),
                    native_sources_sha256=tpkg.file_hash(sources),
                    native_bootstrap_sha256=tpkg.file_hash(output / 'bootstrap.serial'),
                    gcc_comparison_sha256=tpkg.file_hash(comparison))
    archive = output / 'rebuilt-ed.tpkg'
    tpkg.pack(archive, manifest, tree)
    vm = build / 'ports-vm'
    root = output / 'verification.img'
    root_image.create(root, vm / 'userspace', 'busybox', login='autologin', size_mb=512,
                      packages=manager, fixture_files=[(archive, 'usr/share/rebuilt-ed.tpkg'),
                      ('tests/toolchain/rebuilt-ed.sh', 'usr/bin/rebuilt-ed')])
    subprocess.run(['python3', 'tools/ahci_test.py', '--profile', 'root', '--shell',
                    '--shell-kind', 'busybox', '--one-disk', '--sdk-smoke', '--rebuilt-ed',
                    '--root-source', root, '--executables', vm / 'userspace', '--disk',
                    vm / 'images/tunix.img', '--output', output / 'verification'], check=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--build-dir', required=True, type=Path)
    parser.add_argument('--root', required=True, type=Path)
    parser.add_argument('--manager-root', required=True, type=Path)
    parser.add_argument('--directory', required=True, type=Path)
    parser.add_argument('--sources', required=True, type=Path)
    parser.add_argument('--size-mib', type=int, default=32768)
    parser.add_argument('--prepared', action='store_true', help='run on the existing dedicated build disk')
    parser.add_argument('--jobs', type=int, choices=range(1, 33), default=default_jobs())
    parser.add_argument('--memory-mib', type=int)
    args = parser.parse_args()
    if args.memory_mib is None:
        args.memory_mib = bootstrap_memory_mib(args.jobs)
    build, output = args.build_dir.resolve(), args.directory.resolve()
    output.mkdir(parents=True, exist_ok=True)
    if args.memory_mib < 1024:
        parser.error('the build guest requires at least 1024 MiB')
    disk = output / 'build.img'
    if args.prepared and (not disk.is_file() or disk.is_symlink()):
        parser.error('prepared disk must be a regular build.img')
    if not args.prepared and os.path.lexists(disk):
        parser.error('persistent disk already exists; select a new --directory for a clean bootstrap')
    vm = build / 'ports-vm'
    subprocess.run(['make', 'disk', 'root-programs', 'check-gpr', 'BUILD_DIR=' + str(vm),
                    'ROOT_DISK=1', 'ROOT_TRANSPORT=ahci', 'ROOT_BOOT_TEST=1', 'BUSYBOX=1',
                    'BASH=0', 'SELF_TESTS=0', 'SCHED_DEBUG=0'], check=True, close_fds=False)
    if not args.prepared:
        runner = output / 'native-build'
        subprocess.run([build / 'sdk/bin/x86_64-unknown-tunix-gcc', '-O2', 'tests/toolchain/build-user.c',
                        '-o', runner], check=True)
        entry = output / 'entry.sh'
        # Publish the identity of the bundle actually opened on the build disk.
        # A prepared-disk retry must never attest a different host-side bundle.
        entry.write_text(f'export TUNIX_BUILD_JOBS={args.jobs}\necho build-jobs={args.jobs}\n'
                         'sha256sum /usr/share/toolchain-sources.tar || exit 1\n'
                         'exec /usr/bin/bash /usr/share/bootstrap.sh\n')
        root_image.create(disk, vm / 'userspace', 'busybox', size_mb=args.size_mib, login='autologin',
                          packages=args.root, fixture_files=[(runner, 'usr/bin/native-build'),
                          (entry, 'usr/share/native-build.sh'), (args.sources, 'usr/share/toolchain-sources.tar', 0o644),
                          ('tests/toolchain/bootstrap.sh', 'usr/share/bootstrap.sh')])
    with tempfile.TemporaryDirectory() as tmp:
        qmp = Path(tmp) / 'control'
        qtest = Path(tmp) / 'pci'
        log = output / 'bootstrap.serial'
        if log.exists():
            log.rename(output / f'bootstrap-{time.time_ns()}.serial')
        log.touch(exist_ok=False)
        command = [str(LOCAL_QEMU), '-machine', 'q35,kernel-irqchip=split', '-accel', 'kvm',
                   '-cpu', 'host,migratable=off', '-smp', str(max(2, args.jobs)),
                   '-m', str(args.memory_mib),
                   '-drive', f'file={vm}/images/tunix.img,format=raw,if=ide,index=0,snapshot=on',
                   '-device', 'pcie-root-port,id=storageport,bus=pcie.0,addr=5,chassis=5',
                   '-device', 'ich9-ahci,id=storage,bus=storageport,addr=0',
                   '-drive', f'file={disk},format=raw,if=none,id=data0',
                   '-device', 'ide-hd,drive=data0,bus=storage.0,logical_block_size=512,physical_block_size=4096',
                   '-fw_cfg', 'name=opt/tunix/iommu,string=q35-isolated-v1',
                   '-device', 'amd-iommu,id=vi,dma-remap=on,intremap=on,xtsup=on,device-iotlb=off',
                   '-qmp', f'unix:{qmp},server=on,wait=off', '-display', 'none', '-monitor', 'none',
                   '-serial', f'file:{log}', '-nic', 'none', '-no-reboot',
                   '-qtest', f'unix:{qtest},server=on,wait=off', '-qtest-log', '/dev/null', '-S']
        with log.open('rb') as serial, subprocess.Popen(command) as process:
            try:
                acs = pci_group_fixture.configure(qtest, True, ports=(5,))
                (output / 'acs.json').write_text(json.dumps(acs, indent=2))
                qmp_commands(qmp, [('cont', {})])
                monitor(process, serial, has_shell_prompt, 90)
                keyboard = Keyboard(qmp)
                keyboard.type_text('/usr/bin/native-build\n')
                result = monitor(process, serial, lambda text: 'build metrics:' in text and has_shell_prompt(text),
                                 48 * 60 * 60)
                keyboard.type_text('/bin/shutdown\n')
                monitor(process, serial, lambda text: 'filesystems frozen and clean' in text, 90)
                process.wait(timeout=60)
                if process.returncode or 'GNU native three-stage bootstrap and rebuilt ed passed' not in result:
                    raise RuntimeError('native bootstrap failed; disk and transcript retained at ' + str(output))
                metrics = re.search(r'build metrics: elapsed_ms=(\d+) sampled_group_rss_bytes=(\d+) '
                                    r'sampled_filesystem_used_bytes=(\d+) valid=1\b', result)
                if not metrics:
                    raise RuntimeError('native bootstrap completed without valid resource samples')
                fields = ('elapsed_ms', 'sampled_group_rss_bytes', 'sampled_filesystem_used_bytes')
                measurement = dict(zip(fields, map(int, metrics.groups())))
                measurement.update(vcpus=max(2, args.jobs), memory_mib=args.memory_mib)
                (output / 'metrics.json').write_text(json.dumps(measurement, indent=2) + '\n')
                print('PASS: native bootstrap; disk and transcript at', output)
            finally:
                if process.poll() is None:
                    process.terminate()

    expected = (tpkg.file_hash(args.sources) + '  /usr/share/toolchain-sources.tar').encode()
    with log.open('rb') as stream:
        if not any(line.strip() == expected for line in stream):
            raise RuntimeError('bootstrap transcript does not match the supplied source bundle')
    transcripts = [log]
    if args.prepared:
        # An install retry can reuse the compared compiler after bootstrap-lean
        # has reclaimed stage two. Retain the earlier comparison in provenance.
        transcripts.extend(sorted(output.glob('bootstrap-*.serial'), reverse=True))
    comparison = comparison_evidence(transcripts, expected)
    qualify_product(build, output, disk, args.sources, args.manager_root, comparison)


if __name__ == '__main__':
    main()
