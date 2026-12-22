#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Run an existing native ld command through GCC's full-LTO linker plugin.

Keep linker arguments separate with -Xlinker; never add host startup objects or
runtime libraries. exec preserves GNU Make's inherited jobserver descriptors.
"""
import argparse
import os
from pathlib import Path
import shlex


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--compiler', required=True)
    parser.add_argument('--flags-file', type=Path, required=True)
    parser.add_argument('arguments', nargs=argparse.REMAINDER)
    args = parser.parse_args()
    flags = [f for f in shlex.split(args.flags_file.read_text()) if f.startswith('-')]
    forwarded = args.arguments
    if forwarded[:1] == ['--']:
        forwarded = forwarded[1:]
    # Explicit driver modes prevent its distribution defaults selecting host PIE
    # startup/loader behavior. Original ld flags still determine the native ABI.
    shared = '-shared' in forwarded
    if shared:
        flags = [f for f in flags if f not in ('-fPIE', '-fpie')] + ['-fPIC']
    mode = '-shared' if shared else '-pie' if '-pie' in forwarded else '-no-pie'
    command = shlex.split(args.compiler) + flags + ['-nostdlib', mode,
                '-flto=jobserver' if '--jobserver-auth=' in os.environ.get('MAKEFLAGS', '')
                else '-flto=1']
    for flag in forwarded:
        command += ['-Xlinker', flag]
    os.execvp(command[0], command)


if __name__ == '__main__':
    main()
