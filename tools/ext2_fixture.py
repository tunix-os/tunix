#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Create disposable ext2 images with standard tools, without mounting them."""
import argparse
import hashlib
import os
import shutil
from pathlib import Path
import struct
import subprocess

PAYLOAD = bytes((i * 13 + i // 257) & 255 for i in range(1024 * 1024 + 123))


def run(*args):
    result = subprocess.run(args, capture_output=True)
    if result.returncode:
        raise RuntimeError(f"{args}: {result.stderr.decode(errors='replace')}")
    return result.stdout + result.stderr


def volume(directory, block=1024, inode_bytes=256, executables=None, tools=None, indexed=False,
           ext4_features=None, blocks_per_group=None, extra_programs=None, linux_root=None):
    directory = Path(directory)
    directory.mkdir(parents=True, exist_ok=True)
    root = directory / 'root'
    root.mkdir(exist_ok=True)
    (root / 'hello').write_bytes(b'Hello from ext2 on disk!\n')
    (root / 'payload').write_bytes(PAYLOAD)
    (root / 'empty').write_bytes(b'')
    (root / 'program').write_bytes(b'Executable loading is a later milestone\n')
    os.chmod(root / 'program', 0o4755)
    (root / 'acl').write_bytes(b'ACL-protected file\n')
    (root / 'sub').mkdir(exist_ok=True)
    (root / 'sub' / 'nested').write_bytes(b'nested ext2 file\n')
    (root / 'records').write_bytes(b''.join(struct.pack('<I', i) for i in range(4096)))
    for name, target in [('relative', 'hello'), ('absolute', '/mnt/hello'),
                         ('parent', '../hello'), ('loop', 'loop'),
                         ('longlink', './' * 40 + 'hello')]:
        p = root / name
        if p.is_symlink(): p.unlink()
        p.symlink_to(target)
    (root / 'search').mkdir(exist_ok=True)
    (root / 'search' / 'file').write_bytes(b'search permission\n')
    os.chmod(root / 'search', 0o700)
    run('setfacl', '-m', 'u:1001:--x,m::--x', str(root / 'search'))
    os.chmod(root, 0o755)
    os.chmod(root / 'sub', 0o755)
    os.chmod(root / 'hello', 0o644)
    os.chmod(root / 'acl', 0o600)
    run('setfacl', '-m', 'u:1001:r--,g:3001:r--,m::r--,o::---', str(root / 'acl'))
    run('setfacl', '-m', 'd:u::rwx,d:g::r-x,d:o::---', str(root / 'sub'))
    os.setxattr(root / 'acl', 'user.keep', b'unrelated attribute value ' * 8)
    os.setxattr(root / 'sub', 'user.keep', b'inline metadata')
    if tools:
        for name in ('getfacl', 'setfacl', 'privileged-static', 'privileged-dynamic'):
            shutil.copyfile(Path(tools) / (name + '.elf'), root / name)
            os.chmod(root / name, 0o755)
        shutil.copyfile(Path(tools) / 'ld.so', root / 'ld-priv.so')
        os.chmod(root / 'ld-priv.so', 0o755)
        dynamic = (root / 'privileged-dynamic').read_bytes()
        assert dynamic.count(b'/mnt/ld-priv.so') == 1
        (root / 'privileged-link').write_bytes(dynamic.replace(b'/mnt/ld-priv.so', b'/mnt/ld-link.so'))
        os.chmod(root / 'privileged-link', 0o755)
        (root / 'ld-link.so').symlink_to('ld-priv.so')
    if executables:
        executables = Path(executables)
        for source, dest in [('disk-static.elf', 'disk-static'), ('disk-dynamic.elf', 'disk-dynamic'),
                             ('ld.so', 'ld-disk.so'), ('ld.so', 'ld-tunix.so'),
                             ('libdisk.so', 'libdisk.so'), ('libtest.so', 'libtest.so')]:
            shutil.copyfile(executables / source, root / dest)
            os.chmod(root / dest, 0o644 if dest.startswith('lib') else 0o755)
        for name, expected in (extra_programs or {}).items():
            dest = root / name.removesuffix('.elf')
            if not dest.resolve().is_relative_to(root.resolve()) or dest.exists():
                raise ValueError(f'invalid extra program {name}')
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(executables / name, dest)
            if hashlib.sha256(dest.read_bytes()).hexdigest() != expected:
                raise ValueError(f'{name} changed after preflight')
            os.chmod(dest, 0o755)
        for library in sorted(executables.glob('libdisk-tls-*.so')):
            shutil.copyfile(library, root / library.name)
            os.chmod(root / library.name, 0o644)
        shutil.copyfile(root / 'disk-static', root / 'denied')
        os.chmod(root / 'denied', 0o644)
        shutil.copyfile(root / 'disk-static', root / 'execute-only')
        os.chmod(root / 'execute-only', 0o711)  # Host mkfs must still read the source.
        shutil.copyfile(root / 'disk-static', root / 'set-id')
        os.chmod(root / 'set-id', 0o6755)
        shutil.copyfile(root / 'disk-static', root / 'acl-exec')
        os.chmod(root / 'acl-exec', 0o700)
        run('setfacl', '-m', 'u:1001:--x,m::--x', str(root / 'acl-exec'))
        dynamic = (root / 'disk-dynamic').read_bytes()
        assert dynamic.count(b'/mnt/ld-disk.so') == 1
        (root / 'bad-interp').write_bytes(dynamic.replace(b'/mnt/ld-disk.so', b'/mnt/no-disk.so'))
        os.chmod(root / 'bad-interp', 0o755)
    if indexed:
        for n in range(64):
            (root / (f'index-{n:03d}-' + 'x' * 80)).write_bytes(b'indexed fixture\n')
    if extra_programs and not linux_root:
        (root / 'lx-work').mkdir()
        (root / 'lx-work').chmod(0o777)
    size = 64 << 20
    if linux_root:
        from lx.tunix_fixture import install_runtime
        install_runtime(linux_root, root)
        size += sum(path.lstat().st_size + block for path in root.rglob('*'))
        size = (size + (1 << 20) - 1) & -(1 << 20)
    path = directory / 'ext2.raw'
    with path.open('wb') as f: f.truncate(size)
    if ext4_features is None:
        fs = ['-t', 'ext2', '-O', 'none,filetype,ext_attr,sparse_super,large_file' +
              (',resize_inode,dir_index' if indexed else '')]
    else:
        fs = ['-t', 'ext4', '-i', '16384'] + (['-O', ext4_features] if ext4_features else [])
    if blocks_per_group:
        fs += ['-g', str(blocks_per_group)]
    log = run('mke2fs', '-q', '-F', '-b', str(block), '-I', str(inode_bytes),
              *fs, '-d', str(root), str(path))
    (directory / 'mkfs.txt').write_bytes(log)
    commands = ['set_inode_field /acl uid 2000', 'set_inode_field /acl gid 3000',
                'set_inode_field /search uid 2000', 'set_inode_field /search gid 3000',
                'set_inode_field /hello uid 70000', 'set_inode_field /hello gid 80000',
                'ln /hello /hard', 'set_inode_field /hello links_count 2']
    if tools:
        for name in ('privileged-static','privileged-dynamic','privileged-link','ld-priv.so'):
            commands += [f'set_inode_field /{name} uid 0', f'set_inode_field /{name} gid 4001',
                         f'set_inode_field /{name} mode {"0100755" if name == "ld-priv.so" else "0106755"}']
        commands += ['set_inode_field / uid 0']
    if executables:
        commands += ['set_inode_field /execute-only mode 0100111']
    # A sparse inode reaches triple indirection without filling a multi-GB file.
    commands += ['write /dev/null sparse', 'set_inode_field /sparse mode 0100644']
    logical = 12 + block // 4 + (block // 4) ** 2
    commands += [f'fallocate /sparse {logical} {logical}',
                 f'set_inode_field /sparse size {(logical + 1) * block}']
    script = directory / 'debugfs.commands'
    script.write_text('\n'.join(commands) + '\n')
    (directory / 'debugfs.txt').write_bytes(run('debugfs', '-w', '-f', str(script), str(path)))
    # debugfs operations do not update all summary counts; repair only this
    # disposable host fixture, then require a clean read-only verification.
    result = subprocess.run(['e2fsck', '-fyD' if indexed else '-fy', str(path)], capture_output=True)
    if result.returncode not in (0, 1): raise RuntimeError(result.stderr.decode())
    (directory / 'fsck.txt').write_bytes(run('e2fsck', '-fn', str(path)))
    return path


def disk(directory, executables=None, tools=None, indexed=False, block=1024, ext4_features=None,
         ext4_data=None, extra_programs=None, linux_root=None):
    path = volume(directory, block=block, executables=executables, tools=tools, indexed=indexed,
                  ext4_features=ext4_features, extra_programs=extra_programs, linux_root=linux_root)
    if ext4_data:
        option = 'journal_data' if ext4_data == 'journal' else 'journal_data_' + ext4_data
        run('tune2fs', '-o', option, str(path))
    data = path.read_bytes()
    prefix = bytearray(2048 * 512)
    if extra_programs and not linux_root:
        marker = b'tunix-lx-work\0'
        prefix[:len(marker)] = marker
    prefix[510:512] = b'\x55\xaa'
    prefix[450] = 0x83
    struct.pack_into('<II', prefix, 454, 2048, len(data) // 512)
    return prefix + data


def large_directory(directory):
    root = directory / 'root'
    entries = root / 'large'
    entries.mkdir(parents=True)
    fd = os.open(entries, os.O_RDONLY | os.O_DIRECTORY)
    try:
        for n in range(68000):
            name = f'{n:05d}-' + 'x' * 240
            os.close(os.open(name, os.O_CREAT | os.O_WRONLY, 0o600, dir_fd=fd))
    finally:
        os.close(fd)
    path = directory / 'large.raw'
    with path.open('wb') as image:
        image.truncate(512 * 1024 * 1024)
    run('mke2fs', '-q', '-F', '-t', 'ext2', '-b', '4096', '-N', '75000',
        '-O', 'none,filetype,ext_attr,sparse_super,large_file,dir_index', '-d', str(root),
        str(path))
    result = subprocess.run(['e2fsck', '-fyD', str(path)], capture_output=True)
    if result.returncode not in (0, 1):
        raise RuntimeError(result.stderr.decode())
    run('e2fsck', '-fn', str(path))


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    parser.add_argument('--large-directory', action='store_true')
    args = parser.parse_args()
    if args.large_directory:
        large_directory(args.output)
    else:
        for block in [1024, 2048, 4096]: volume(args.output / str(block), block)
        volume(args.output / "128", 1024, 128)
