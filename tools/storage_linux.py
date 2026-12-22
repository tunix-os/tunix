# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Build a small Linux storage peer from local binaries. No host mounts."""
from pathlib import Path
import shutil
import subprocess


def initramfs(work, kernel, commands, programs=(), builtin=False, *,
              files=(), drivers=('8250', 'ahci', 'sd_mod', 'nvme', 'ext4')):
    """Install a static shell and the guest kernel's matching storage modules."""
    root = work / 'initroot'
    for directory in ('bin', 'dev', 'proc', 'sys', 'mnt', 'modules', 'tmp'):
        (root / directory).mkdir(parents=True)
    shutil.copy2('/bin/busybox', root / 'bin/busybox')
    (root / 'bin/sh').symlink_to('busybox')
    for program in programs:
        shutil.copy2(program, root / program.name)
    for source, destination in files:
        target = root / destination
        if not target.resolve().is_relative_to(root) or target.exists():
            raise ValueError(f'invalid initramfs path {destination}')
        target.parent.mkdir(parents=True, exist_ok=True)
        shutil.copy2(source, target)
    modules = []
    version = kernel.name.removeprefix('vmlinuz-')
    for driver in (() if builtin else drivers):
        lines = subprocess.check_output(['modprobe', '--set-version', version,
                                         '--show-depends', driver], text=True)
        for line in lines.splitlines():
            if not line.startswith('insmod '):
                continue
            source = Path(line.split()[1])
            decoder = {'.zst': 'zstd', '.xz': 'xz', '.gz': 'gzip'}.get(source.suffix)
            target = root / 'modules' / (source.stem if decoder else source.name)
            if target.name in modules:
                continue
            if decoder:
                with target.open('wb') as f:
                    subprocess.run([decoder, '-dc', source], stdout=f, check=True)
            else:
                shutil.copy2(source, target)
            modules.append(target.name)
    script = '#!/bin/sh\nset -eu\nexport PATH=/bin\n/bin/busybox --install -s /bin\n'
    script += 'mount -t proc proc /proc\nmount -t sysfs sys /sys\nmount -t devtmpfs dev /dev\n'
    script += ''.join(f'insmod /modules/{name}\n' for name in modules)
    # The host reads serial only. Wait for the asynchronous NVMe scan in
    # devtmpfs before admitting the test commands.
    script += 'exec > /dev/ttyS0 2>&1\nsleep 2\nuname -a\n'
    (root / 'init').write_text(script + commands)
    (root / 'init').chmod(0o755)
    archive = work / 'init.cpio'
    names = '\n'.join(['.'] + [str(p.relative_to(root)) for p in root.rglob('*')]) + '\n'
    with archive.open('wb') as f:
        subprocess.run(['cpio', '-o', '-H', 'newc'], cwd=root, input=names.encode(),
                       stdout=f, check=True)
    return archive
