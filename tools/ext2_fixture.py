#!/usr/bin/env python3
"""Create disposable ext2 images with standard tools, without mounting them."""
import argparse
import os
from pathlib import Path
import struct
import subprocess

PAYLOAD = bytes((i * 13 + i // 257) & 255 for i in range(1024 * 1024 + 123))


def run(*args):
    result = subprocess.run(args, check=True, capture_output=True)
    return result.stdout + result.stderr


def volume(directory, block=1024, inode_bytes=256):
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
    path = directory / 'ext2.raw'
    with path.open('wb') as f: f.truncate(64 * 1024 * 1024)
    log = run('mke2fs', '-q', '-F', '-t', 'ext2', '-b', str(block), '-I', str(inode_bytes),
              '-O', 'none,filetype,ext_attr,sparse_super,large_file', '-d', str(root), str(path))
    (directory / 'mkfs.txt').write_bytes(log)
    commands = ['set_inode_field /acl uid 2000', 'set_inode_field /acl gid 3000',
                'set_inode_field /search uid 2000', 'set_inode_field /search gid 3000',
                'set_inode_field /hello uid 70000', 'set_inode_field /hello gid 80000',
                'ln /hello /hard', 'set_inode_field /hello links_count 2']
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
    result = subprocess.run(['e2fsck', '-fy', str(path)], capture_output=True)
    if result.returncode not in (0, 1): raise RuntimeError(result.stderr.decode())
    (directory / 'fsck.txt').write_bytes(run('e2fsck', '-fn', str(path)))
    return path


def disk(directory):
    data = volume(directory).read_bytes()
    prefix = bytearray(2048 * 512)
    prefix[510:512] = b'\x55\xaa'
    prefix[450] = 0x83
    struct.pack_into('<II', prefix, 454, 2048, len(data) // 512)
    return prefix + data


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path)
    args = parser.parse_args()
    for block in [1024, 2048, 4096]: volume(args.output / str(block), block)
    volume(args.output / "128", 1024, 128)
