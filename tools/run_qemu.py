#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Interactive QEMU with reviewed preboot ACS setup and disposable EFI variables."""
import argparse
import fcntl
from contextlib import ExitStack
import json
import os
from pathlib import Path
import re
import subprocess
import tempfile

import pci_group_fixture
from qemu_affinity import Qmp
from qemu_platform import gpu_device_options
import uefi


def display_device(model, modes, single=False):
    """Describe one GPU. QEMU validates its model-specific scanout limit."""
    outputs = []
    for index, mode in enumerate(modes.split(','), 1):
        match = re.fullmatch(r'([1-9][0-9]*)x([1-9][0-9]*)', mode.strip())
        if not match:
            raise ValueError(f'expected WIDTHxHEIGHT in QEMU_GPU_OUTPUTS, got {mode!r}')
        width, height = map(int, match.groups())
        outputs.append(dict(name=f'Screen {index}', xres=width, yres=height))
    device = dict(driver=model, bus='gpurp', id='display0', iommu_platform=True,
                  max_outputs=len(outputs), **gpu_device_options(model))
    if single:
        if len(outputs) != 1:
            raise ValueError('single-viewer display requires exactly one output')
        device.update(xres=outputs[0]['xres'], yres=outputs[0]['yres'])
    else:
        device['outputs'] = outputs
    return json.dumps(device)


def audio_backend(qemu, runtime):
    """Pick an available desktop API. Never grab a raw host device on auto."""
    result = subprocess.run([qemu, '-audiodev', 'help'], text=True,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    drivers = {line.strip() for line in result.stdout.splitlines()}
    for name, socket in (('pipewire', 'pipewire-0'), ('pa', 'pulse/native')):
        if name in drivers and (runtime / socket).is_socket():
            return name
    return 'none'


def audio_options(qemu, backend, microphone):
    if backend == 'auto':
        runtime = Path(os.environ.get('XDG_RUNTIME_DIR', f'/run/user/{os.getuid()}'))
        backend = audio_backend(qemu, runtime)
        if backend == 'none':
            print('QEMU audio has no desktop backend. Using the null sink.', flush=True)
    # VirtIO Sound exposes output first. Adding a second stream allows
    # host capture, so require explicit opt-in even on a null backend.
    streams = 2 if microphone else 1
    return ['-audiodev', f'{backend},id=sound,timer-period=2000',
            '-device', 'pcie-root-port,id=sndrp,bus=pcie.0,addr=7,chassis=7,hotplug=off',
            '-device', 'virtio-sound-pci,bus=sndrp,addr=0,audiodev=sound,'
                       f'iommu_platform=on,streams={streams}']


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    uefi.arguments(parser)
    parser.add_argument('--storage', type=Path, help='exclusive persistent root data image')
    parser.add_argument('--usb-storage', action='store_true', help='root disk is on xHCI')
    parser.add_argument('--gpu', action='store_true')
    parser.add_argument('--single-output', action='store_true')
    parser.add_argument('--gpu-outputs', nargs=2, metavar=('MODEL', 'MODES'),
                        help='virtio GPU and comma-separated WIDTHxHEIGHT modes')
    parser.add_argument('--usb', action='store_true')
    parser.add_argument('--audio', default='off', choices=('off', 'auto', 'pa', 'alsa', 'none', 'pipewire'))
    parser.add_argument('--microphone', action='store_true')
    parser.add_argument('--nic', action='store_true')
    parser.add_argument('--hold', action='store_true', help='leave vCPUs stopped for GDB')
    parser.add_argument('--report', type=Path, default=Path('build/normal-nic/acs.json'))
    parser.add_argument('command', nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.command[1:] if args.command[:1] == ['--'] else args.command
    ports = tuple(slot for slot, present in (
        (2, args.gpu), (3, args.nic), (5, args.storage and not args.usb_storage), (6, args.usb),
        (7, args.audio != 'off'),
    ) if present)
    if not command:
        parser.error('provide the QEMU command after --')
    if args.audio != 'off':
        command += audio_options(command[0], args.audio, args.microphone)
    elif args.microphone:
        parser.error('--microphone requires --audio')
    if args.gpu_outputs:
        if not args.gpu:
            parser.error('--gpu-outputs requires --gpu')
        try:
            command += ['-device', display_device(*args.gpu_outputs, single=args.single_output)]
        except ValueError as error:
            parser.error(str(error))
    with ExitStack() as stack, tempfile.TemporaryDirectory(prefix='tunix-run-') as work:
        if args.storage:
            from root_image import regular
            regular(args.storage)
            lock=stack.enter_context(Path(str(args.storage)+'.lock').open('a'))
            fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
        qmp, qtest = Path(work) / 'qmp', Path(work) / 'qtest'
        extra = uefi.flags(args, work)
        if ports:
            extra += ['-S', '-qmp', f'unix:{qmp},server=on,wait=off',
                      '-qtest', f'unix:{qtest},server=on,wait=off', '-qtest-log', '/dev/null']
        process = subprocess.Popen([command[0], *extra, *command[1:]])
        try:
            if ports:
                with_qmp = Qmp(qmp, process)
                try:
                    evidence = pci_group_fixture.configure(qtest, True, ports=ports)
                    args.report.parent.mkdir(parents=True, exist_ok=True)
                    args.report.write_text(json.dumps(evidence, indent=2) + '\n')
                    if not args.hold:
                        with_qmp.command('cont')
                finally:
                    with_qmp.close()
            return process.wait()
        except KeyboardInterrupt:
            return 130
        finally:
            if process.poll() is None:
                process.terminate()
                try:
                    process.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    process.kill()
                    process.wait()


if __name__ == '__main__':
    raise SystemExit(main())
