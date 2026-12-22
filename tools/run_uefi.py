#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Launch interactive QEMU with a disposable OVMF variable store."""
import argparse
from pathlib import Path
import subprocess
import tempfile
import uefi


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    uefi.arguments(parser)
    parser.add_argument('command', nargs=argparse.REMAINDER)
    args = parser.parse_args()
    args.uefi = True
    command = args.command[1:] if args.command[:1] == ['--'] else args.command
    if not command:
        parser.error('provide the QEMU command after --')
    with tempfile.TemporaryDirectory(prefix='tunix-ovmf-') as work:
        process = subprocess.Popen([command[0], *uefi.flags(args, Path(work)), *command[1:]])
        try:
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
