#!/usr/bin/env python3
"""Interactive QEMU with reviewed preboot ACS setup and disposable EFI variables."""
import argparse
import fcntl
from contextlib import ExitStack
import json
from pathlib import Path
import subprocess
import tempfile

import pci_group_fixture
from qemu_affinity import Qmp
import uefi


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    uefi.arguments(parser)
    parser.add_argument('--storage', type=Path, help='exclusive persistent root data image')
    parser.add_argument('--usb-storage', action='store_true', help='root disk is on xHCI')
    parser.add_argument('--gpu', action='store_true')
    parser.add_argument('--usb', action='store_true')
    parser.add_argument('--nic', action='store_true')
    parser.add_argument('--hold', action='store_true', help='leave vCPUs stopped for GDB')
    parser.add_argument('--report', type=Path, default=Path('build/normal-nic/acs.json'))
    parser.add_argument('command', nargs=argparse.REMAINDER)
    args = parser.parse_args()
    command = args.command[1:] if args.command[:1] == ['--'] else args.command
    ports = tuple(slot for slot, present in (
        (2, args.gpu), (3, args.nic), (5, args.storage and not args.usb_storage), (6, args.usb),
    ) if present)
    if not command:
        parser.error('provide the QEMU command after --')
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
