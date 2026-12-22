# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Per-VM OVMF pflash configuration; variable templates are never modified."""
from pathlib import Path
import shutil


def arguments(parser):
    parser.add_argument('--uefi', action='store_true', help='boot with OVMF (Secure Boot off)')
    parser.add_argument('--ovmf-code', type=Path, default=Path('/usr/share/OVMF/OVMF_CODE_4M.fd'))
    parser.add_argument('--ovmf-vars', type=Path, default=Path('/usr/share/OVMF/OVMF_VARS_4M.fd'))


def flags(args, work):
    if not args.uefi:
        return []
    variables = Path(work) / 'OVMF_VARS.fd'
    shutil.copyfile(args.ovmf_vars, variables)
    return ['-drive', f'if=pflash,format=raw,unit=0,readonly=on,file={args.ovmf_code.resolve()}',
            '-drive', f'if=pflash,format=raw,unit=1,file={variables.resolve()}']
