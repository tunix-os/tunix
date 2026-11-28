#!/usr/bin/env python3
"""Build a GPT survey stick as a regular file, using a matching host Linux kernel/module tree."""

import argparse
import gzip
import lzma
import os
from pathlib import Path
import re
import shutil
import struct
import subprocess
import tempfile
import uuid

MIB = 1 << 20
LINUX_SCRIPTS = Path(__file__).resolve().parent
MODULES = ('xhci_pci', 'ehci_pci', 'ohci_pci', 'uhci_hcd', 'sd_mod', 'usb_storage', 'uas',
           'ext4', '8250')


def run(*args, **kwargs):
    subprocess.run(args, check=True, **kwargs)


def kernel_release(path):
    with path.open('rb') as image:
        header = image.read(1024)
        if header[0x202:0x206] != b'HdrS':
            raise ValueError(f'{path} is not a Linux x86 boot image')
        offset, = struct.unpack_from('<H', header, 0x20e)
        image.seek(512 + offset)
        release = image.read(256).split(b' ', 1)[0]
    if not re.fullmatch(rb'[A-Za-z0-9_+.-]+', release):
        raise ValueError(f'{path} has no usable kernel release in its boot header')
    return release.decode('ascii')


def programs(tree, busybox):
    # Keep the initramfs independent of the host's loader and NSS setup. BusyBox
    # is static. blkid and pciutils use their matching host shared libraries.
    if b'interpreter' in subprocess.check_output(['file', '-L', '-b', busybox]):
        raise ValueError('the survey requires a statically linked BusyBox')
    shutil.copy2(busybox, tree / 'bin/busybox')
    (tree / 'bin/sh').symlink_to('busybox')
    for command in ('blkid', 'lspci'):
        source = shutil.which(command)
        if source is None:
            raise ValueError(f'{command} is required on the build host')
        shutil.copy2(source, tree / 'bin' / command)
        libraries = subprocess.check_output(['ldd', source], text=True)
        if 'not found' in libraries:
            raise ValueError(f'incomplete dependencies for {command}')
        for line in libraries.splitlines():
            match = re.search(r'(/[^\s]+) \(0x[0-9a-f]+\)', line)
            if match:
                source = Path(match[1])
                target = tree / source.relative_to('/')
                target.parent.mkdir(parents=True, exist_ok=True)
                shutil.copy2(source, target)


def modules(tree, release):
    if not (Path('/lib/modules') / release / 'modules.dep').is_file():
        raise ValueError(f'install the matching modules for Linux {release}')
    ordered = {}
    for name in MODULES:
        command = ['modprobe', '--set-version', release, '--show-depends', name]
        result = subprocess.run(command, capture_output=True, text=True)
        if result.returncode:
            if name in ('ohci_pci', 'uhci_hcd', '8250', 'uas'):
                continue  # Optional controllers, serial console and UAS.
            raise ValueError(f'Linux {release} is missing {name}: {result.stderr.strip()}')
        for line in result.stdout.splitlines():
            if line.startswith('builtin '):
                continue
            if not line.startswith('insmod '):
                raise ValueError(f'unsupported module load rule: {line}')
            _, path, *options = line.split()
            if options:
                raise ValueError(f'unsupported module options: {line}')
            source = Path(path)
            ordered[source.name.split('.ko', 1)[0] + '.ko'] = source
    directory = tree / 'modules'
    for name, source in ordered.items():
        target = directory / name
        if source.suffix == '.zst':
            with target.open('wb') as stream:
                run('zstd', '-dc', source, stdout=stream)
        elif source.suffix in ('.gz', '.xz'):
            decoder = gzip.open if source.suffix == '.gz' else lzma.open
            with decoder(source, 'rb') as stream, target.open('wb') as output:
                shutil.copyfileobj(stream, output)
        else:
            shutil.copy2(source, target)
    (directory / 'load-order').write_text(''.join(f'{name}\n' for name in ordered))


def initramfs(work, linux, busybox):
    tree = work / 'initramfs'
    for folder in ('bin', 'proc', 'sys', 'dev', 'modules', 'results'):
        (tree / folder).mkdir(parents=True)
    release = kernel_release(linux)
    programs(tree, busybox)
    modules(tree, release)
    for source, target in (('survey_linux_init.sh', 'init'),
                           ('survey_linux_collect.sh', 'bin/survey-linux')):
        shutil.copy2(LINUX_SCRIPTS / source, tree / target)
        (tree / target).chmod(0o755)
    archive = work / 'linux.cpio'
    names = b''.join(os.fsencode(str(p.relative_to(tree))) + b'\0' for p in sorted(tree.rglob('*')))
    with archive.open('wb') as output:
        run('cpio', '--quiet', '-o', '-H', 'newc', '--owner=0:0', '-0',
            cwd=tree, input=names, stdout=output)
    # An uncompressed initramfs needs
    # no matching CONFIG_RD_* option on the selected Linux kernel.
    return archive, release


def make_esp(work, args, initrd, partuuid):
    config = work / 'grub.cfg'
    log_arg = f' diagnostic_log_buf_len={args.diagnostic_log_buf_len}' if args.diagnostic_log_buf_len else ''
    config.write_text(f'''
set default=0
set timeout=8
if serial --unit=0 --speed=115200; then
    terminal_output console serial
fi
search --no-floppy --file --set=survey /survey/{partuuid}
menuentry "Linux hardware survey" {{
    linux ($survey)/survey/linux rdinit=/init tunix_survey={partuuid} console=ttyS0,115200 console=tty0
    initrd ($survey)/survey/linux.cpio
}}
menuentry "Tunix native survey" {{
    insmod all_video
    set gfxpayload=1920x1080x32,1280x720x32,800x600x32,auto
    echo "Tunix survey loading the kernel"
    multiboot2 ($survey)/survey/tunix.elf root=PARTUUID={partuuid}{log_arg}
}}
'''.lstrip())
    loader = work / 'BOOTX64.EFI'
    run('grub-mkstandalone', '-O', 'x86_64-efi', '-d', args.grub_dir, '--locales=', '--fonts=',
        '--modules=part_gpt fat search search_fs_file linux multiboot2 all_video serial',
        '-o', loader, f'boot/grub/grub.cfg={config}')
    sources = (args.linux, initrd, args.tunix, loader)
    space = sum(p.stat().st_size for p in sources)
    esp_mib = max(64, ((space + MIB - 1) // MIB + 31) // 16 * 16)
    esp = work / 'esp'
    with esp.open('wb') as stream:
        stream.truncate(esp_mib * MIB)
    run('mkfs.fat', '-F', '32', '-n', 'TUNIXSURVEY', esp, stdout=subprocess.DEVNULL)
    run('mmd', '-i', esp, '::/EFI', '::/EFI/BOOT', '::/survey')
    marker = work / str(partuuid)
    marker.touch()
    for source, name in zip((*sources, marker), ('survey/linux', 'survey/linux.cpio',
                            'survey/tunix.elf', 'EFI/BOOT/BOOTX64.EFI', f'survey/{partuuid}')):
        run('mcopy', '-i', esp, source, f'::/{name}')
    return esp


def make_root(work, partuuid, size):
    directory = work / 'root'
    for folder in ('etc', 'surveys', 'dev', 'recovery'):
        (directory / folder).mkdir(parents=True)
    (directory / 'etc/tunix-survey-id').write_text(f'{partuuid}\n')
    (directory / 'etc/fstab').write_text(f'PARTUUID={partuuid} / ext2 rw,nosuid,nodev 0 1\n')
    partition = work / 'ext2'
    with partition.open('wb') as stream:
        stream.truncate(size)
    run('mke2fs', '-q', '-F', '-t', 'ext2', '-b', '4096', '-I', '256', '-m', '0',
        '-O', 'none,filetype,ext_attr,sparse_super,large_file', '-E', 'root_owner=0:0',
        '-L', 'TUNIXSURVEY', '-d', directory, partition)
    # mke2fs -d preserves copied ownership. The root and its two directories
    # must be writable by init even when the image was built unprivileged.
    for path in ('/etc', '/surveys', '/dev', '/recovery', '/etc/fstab', '/etc/tunix-survey-id'):
        for field in ('uid', 'gid'):
            run('debugfs', '-w', '-R', f'set_inode_field {path} {field} 0',
                partition, capture_output=True)
    run('e2fsck', '-fn', partition, stdout=subprocess.DEVNULL)
    return partition


def write_disk(work, output, esp, ext2, partuuid):
    first = MIB
    root = first + esp.stat().st_size
    end = root + ext2.stat().st_size
    image = work / 'survey.img'
    with image.open('wb') as stream:
        stream.truncate(end + MIB)
    run('sgdisk', '-o', '-n', f'1:{first // 512}:{root // 512 - 1}', '-t', '1:ef00',
        '-n', f'2:{root // 512}:{end // 512 - 1}', '-t', '2:8300',
        '-u', f'2:{partuuid}', image, stdout=subprocess.DEVNULL)
    for volume, offset in ((esp, first), (ext2, root)):
        run('dd', f'if={volume}', f'of={image}', 'bs=1M', 'oflag=seek_bytes', f'seek={offset}',
            'conv=notrunc,sparse,fsync', 'status=none')
    if output.is_symlink() or (output.exists() and not output.is_file()):
        raise ValueError('output must be a regular file')
    os.replace(image, output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--linux', type=Path, required=True)
    parser.add_argument('--tunix', type=Path, required=True)
    parser.add_argument('--output', type=Path, required=True)
    parser.add_argument('--busybox', type=Path, default=Path('/bin/busybox'))
    parser.add_argument('--grub-dir', default='/usr/lib/grub/x86_64-efi')
    parser.add_argument('--results-mib', default=256, type=int)
    parser.add_argument('--diagnostic-log-buf-len', help='diagnostic transcript size with optional K/M/G')
    args = parser.parse_args()
    if args.results_mib < 32:
        parser.error('results partition must be at least 32 MiB')
    if args.diagnostic_log_buf_len and not re.fullmatch(r'[0-9]+[KkMmGg]?', args.diagnostic_log_buf_len):
        parser.error('invalid diagnostic transcript size')
    if args.output.resolve() in {p.resolve() for p in (args.linux, args.tunix, args.busybox)}:
        parser.error('output must differ from the input files')
    args.output.parent.mkdir(parents=True, exist_ok=True)
    partuuid = uuid.uuid4()
    try:
        with tempfile.TemporaryDirectory(prefix='.survey-', dir=args.output.parent) as temporary:
            work = Path(temporary)
            linux_initrd, release = initramfs(work, args.linux, args.busybox)
            esp = make_esp(work, args, linux_initrd, partuuid)
            ext2 = make_root(work, partuuid, args.results_mib * MIB)
            write_disk(work, args.output, esp, ext2, partuuid)
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        parser.exit(1, f'survey image build failed: {error}\n')
    print(f'{args.output}: Linux {release} and Tunix survey, results PARTUUID={partuuid}')


if __name__ == '__main__':
    main()
