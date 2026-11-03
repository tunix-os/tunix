#!/usr/bin/env python3
"""Create/check a regular-file ext2 data image without mounts or loop devices."""
import argparse
import fcntl
import os
from pathlib import Path
import shutil
import stat
import struct
import subprocess
import tempfile
import busybox_manifest

FIRST = 2048 * 512
SIZE = 128 * 1024 * 1024


def regular(path):
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode):
        raise ValueError('image must be a regular file, not a symlink or device')


def command(*args):
    return subprocess.run(args, check=True, capture_output=True)


def create(path, programs, shell="keytest"):
    """Caller holds the image lock. Existing data is never replaced implicitly."""
    path = Path(path)
    if path.exists():
        regular(path)
        print(f'Preserving existing root image: {path}')
        return
    programs = Path(programs)
    with tempfile.TemporaryDirectory(prefix='root-image-', dir=path.parent) as tmp:
        tmp = Path(tmp)
        tree = tmp / 'tree'
        for name in ('bin', 'lib', 'dev', 'etc', 'var', 'tmp', 'home', 'mnt', 'recovery', 'proc', 'sys'):
            (tree / name).mkdir(parents=True)
            (tree / name).chmod(0o755)
        (tree / 'tmp').chmod(0o1777)
        for name in ('init','child','keytest','service-demo','edu-driver','nic-driver','nic-info','compat-service','compat-run','stream-service',
                     'getfacl','setfacl','root-demo'):
            shutil.copyfile(programs / (name + '.elf'), tree / 'bin' / name)
            (tree / 'bin' / name).chmod(0o755)
        for name in ('reboot', 'shutdown'):
            shutil.copyfile(programs / 'power.elf', tree / 'bin' / name)
            (tree / 'bin' / name).chmod(0o755)
        for name in ('ps', 'top', 'lscpu', 'lspci', 'lsblk', 'lsusb', 'dmesg'):
            shutil.copyfile(programs / 'process.elf', tree / 'bin' / name)
            (tree / 'bin' / name).chmod(0o755)
        (tree / 'bin/poweroff').symlink_to('/bin/shutdown')
        if shell == 'busybox':
            busybox_manifest.install(programs / 'busybox.elf', tree / 'bin')
        if shell == 'bash':
            shutil.copyfile(programs / 'bash.elf', tree / 'bin/bash')
            (tree / 'bin/bash').chmod(0o755)
        for source, dest in [('ld.so','ld-tunix.so'), ('libtest.so','libtest.so'), ('libloader.so','libloader.so'), ('libtunix-observe.so','libtunix-observe.so')]:
            shutil.copyfile(programs / source, tree / 'lib' / dest)
            (tree / 'lib' / dest).chmod(0o755)
        (tree / 'etc/tunix-root').write_text('tunix ext2 root v1\n')
        tree.chmod(0o755)
        raw = tmp / 'volume'
        with raw.open('wb') as out:
            out.truncate(SIZE)
        command('mke2fs','-q','-F','-t','ext2','-b','4096','-I','256','-m','0',
                '-O','none,filetype,ext_attr,sparse_super,large_file','-d',str(tree),str(raw))
        paths = ['/','/lost+found'] + ['/' + str(p.relative_to(tree)) for p in tree.rglob('*')]
        batch = tmp / 'owners'
        batch.write_text('\n'.join(f'set_inode_field {p} {field} 0' for p in paths for field in ('uid','gid'))+'\n')
        command('debugfs','-w','-f',str(batch),str(raw))
        command('e2fsck','-fn',str(raw))
        header = bytearray(FIRST)
        header[510:512] = b'\x55\xaa'
        header[450] = 0x83
        struct.pack_into('<II',header,454,FIRST//512,SIZE//512)
        result = tmp / 'image'
        with result.open('wb') as out, raw.open('rb') as data:
            out.write(header)
            shutil.copyfileobj(data,out)
            out.flush()
            os.fsync(out.fileno())
        result.chmod(0o600)
        # Hard-link publication refuses races; no overwrite of an existing image.
        os.link(result,path)
        print(f'Created ext2 root image: {path}')


def check(path, repair=False):
    regular(path)
    with path.open('rb') as disk:
        header=disk.read(512)
        if len(header)!=512 or header[510:] != b'\x55\xaa' or header[450]!=0x83:
            raise ValueError('unsupported root image partition table')
        first,count=struct.unpack_from('<II',header,454)
        if first!=FIRST//512 or count*512!=path.stat().st_size-FIRST:
            raise ValueError('root partition bounds mismatch')
        with tempfile.TemporaryDirectory(prefix='root-check-',dir=path.parent) as tmp:
            raw=Path(tmp)/'volume'
            disk.seek(FIRST)
            with raw.open('wb') as out: shutil.copyfileobj(disk,out)
            result=subprocess.run(['e2fsck','-fy' if repair else '-fn',str(raw)])
            if result.returncode not in ((0,1) if repair else (0,)):
                raise RuntimeError(f'filesystem check failed: {result.returncode}')
            # e2fsck -fn can return success for a structurally sound image whose
            # clean-shutdown flag is still clear. Tunix deliberately refuses it.
            with raw.open('rb') as checked:
                checked.seek(1024 + 56)
                magic, state = struct.unpack('<HH', checked.read(4))
            if magic != 0xef53 or state != 1:
                raise RuntimeError(f'ext2 is not clean (state=0x{state:x}); '
                                   'offline repair is required before Tunix can mount it')
            if repair:
                with path.open('r+b') as out, raw.open('rb') as data:
                    out.seek(FIRST)
                    shutil.copyfileobj(data,out)
                    out.flush()
                    os.fsync(out.fileno())


def update_tools(path, programs):
    """Offline, atomic refresh of managed commands; preserve all other disk data."""
    check(path)
    programs = Path(programs).resolve()
    with tempfile.TemporaryDirectory(prefix='root-update-', dir=path.parent) as temp:
        temp = Path(temp)
        volume = temp / 'volume'
        with path.open('rb') as disk, volume.open('wb') as out:
            header = disk.read(FIRST)
            shutil.copyfileobj(disk, out)
        commands = []
        binaries = {name: 'process.elf' for name in
                    ('ps', 'top', 'lscpu', 'lspci', 'lsblk', 'lsusb', 'dmesg')}
        binaries.update(reboot='power.elf', shutdown='power.elf')
        for name, source in binaries.items():
            staged = temp / name
            shutil.copyfile(programs / source, staged)
            commands += [f'rm /bin/{name}', f'write "{staged}" /bin/{name}',
                         f'set_inode_field /bin/{name} mode 0100755',
                         f'set_inode_field /bin/{name} uid 0',
                         f'set_inode_field /bin/{name} gid 0']
        commands += ['rm /bin/poweroff', 'symlink /bin/poweroff /bin/shutdown']
        batch = temp / 'commands'
        batch.write_text('\n'.join(commands) + '\n')
        command('debugfs', '-w', '-f', str(batch), str(volume))
        # debugfs can report command failures with exit status zero. Verify every
        # installed byte before publishing the replacement disk.
        for name, source in binaries.items():
            result = command('debugfs', '-R', f'cat /bin/{name}', str(volume))
            if result.stdout != (programs / source).read_bytes():
                raise RuntimeError(f'failed to install {name}')
        result = command('debugfs', '-R', 'stat /bin/poweroff', str(volume))
        if b'"/bin/shutdown"' not in result.stdout:
            raise RuntimeError('failed to install poweroff symlink')
        command('e2fsck', '-fn', str(volume))
        replacement = temp / 'image'
        with replacement.open('wb') as out, volume.open('rb') as data:
            out.write(header)
            shutil.copyfileobj(data, out)
            out.flush()
            os.fsync(out.fileno())
        replacement.chmod(stat.S_IMODE(path.stat().st_mode))
        os.replace(replacement, path)
        print(f'Updated managed commands in ext2 root: {path}')


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('action',choices=('create','reset','check','repair','update-tools'))
    parser.add_argument('--image',type=Path,required=True)
    parser.add_argument('--programs',type=Path)
    parser.add_argument('--shell', choices=('busybox', 'bash', 'keytest'), default='keytest')
    args=parser.parse_args()
    args.image.parent.mkdir(parents=True,exist_ok=True)
    with (Path(str(args.image)+'.lock')).open('a') as lock:
        fcntl.flock(lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
        if args.action in ('create','reset'):
            if args.programs is None: parser.error('--programs required')
            if args.action=='reset' and args.image.exists():
                regular(args.image)
                args.image.unlink()
            create(args.image,args.programs,args.shell)
        elif args.action == 'update-tools':
            if args.programs is None: parser.error('--programs required')
            update_tools(args.image, args.programs)
        else: check(args.image,args.action=='repair')

if __name__=='__main__':
    main()
