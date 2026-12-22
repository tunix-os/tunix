#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Stage a complete native root archive; never open or format a destination disk."""
import argparse
import hashlib
import json
import os
from pathlib import Path
import shutil
import stat
import tarfile
import tempfile
import root_image


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--programs', type=Path, required=True)
    parser.add_argument('--loader', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--interfaces', type=Path, help='Explicit network interfaces policy to stage')
    parser.add_argument('--root-uuid', required=True, help='Filesystem UUID of the destination partition')
    # This exports files to a pre-existing installation, historically ext2.
    parser.add_argument('--filesystem', choices=root_image.FILESYSTEM_FEATURES, default='ext2',
                        help='Actual destination format for fstab (default: ext2)')
    args = parser.parse_args()
    args.output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='root-bundle-', dir=args.output) as temp:
        tree = Path(temp) / 'root'
        inventory = root_image.stage_tree(args.programs, tree, root_uuid=args.root_uuid,
                                          filesystem=args.filesystem)
        # Disk ports load this SONAME on exec. Keep both sides of service-backed
        # libc dispatch in the same installation and checksum inventory.
        libc = tree / 'lib/libc.so.1'
        shutil.copyfile(args.programs / libc.name, libc)
        libc.chmod(0o755)
        if args.interfaces:
            policy = args.interfaces.read_bytes()
            if not policy or len(policy) > 16384 or b'\0' in policy:
                raise ValueError('interfaces policy must be nonempty text within 16 KiB')
            (tree / 'etc/network/interfaces').write_bytes(policy)
            (tree / 'etc/network/interfaces').chmod(0o644)
        boot = tree / 'tunix/installed'
        boot.mkdir(parents=True)
        shutil.copyfile(args.loader, boot / 'tunix-root.efi')
        (boot / 'tunix-root.efi').chmod(0o644)
        entries = {}
        for path in sorted(tree.rglob('*')):
            info = path.lstat()
            entry = {'mode': stat.S_IMODE(info.st_mode)}
            if path.is_symlink():
                entry.update(kind='link', target=os.readlink(path))
            elif path.is_dir():
                entry.update(kind='directory')
            else:
                entry.update(kind='file', sha256=hashlib.sha256(path.read_bytes()).hexdigest(), size=info.st_size)
            entries[str(path.relative_to(tree))] = entry
        assert set(inventory) <= set(entries)
        manifest = {'version': 1, 'entries': entries}
        (tree / 'etc/tunix-install.json').write_text(json.dumps(manifest, indent=2)+'\n')
        def owner(info):
            info.uid = info.gid = 0
            info.uname = info.gname = 'root'
            return info
        archive = args.output / 'root.tar.gz'
        with tarfile.open(archive, 'w:gz') as tar:
            for path in sorted(tree.iterdir()):
                tar.add(path, arcname=path.name, filter=owner)
        digest = hashlib.sha256(archive.read_bytes()).hexdigest()
        (args.output / 'root.sha256').write_text(digest+'  root.tar.gz\n')
        print(f'Root bundle: {len(entries)} entries, all {len(inventory)} recovery members; SHA256 {digest}')


if __name__ == '__main__':
    main()
