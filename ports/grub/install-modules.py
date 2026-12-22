# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Copy only GRUB's runtime files from the firmware build directory."""
from pathlib import Path
import shutil
import sys

core = Path(sys.argv[1]) / 'grub-core'
target = Path(sys.argv[2]) / 'usr/lib/grub/x86_64-efi'
target.mkdir(parents=True)
indices = ('command.lst', 'crypto.lst', 'fs.lst', 'moddep.lst', 'partmap.lst',
           'parttool.lst', 'terminal.lst', 'video.lst', 'kernel.img', 'modinfo.sh')
for source in [*(core / name for name in indices), *sorted(core.glob('*.mod'))]:
    output = target / source.name
    shutil.copyfile(source, output)
    output.chmod(0o644)
