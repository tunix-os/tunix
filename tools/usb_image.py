"""Assemble a removable GPT disk image from FAT32 and ext2 volumes."""

import os
import subprocess

MIB = 1 << 20


def write_disk(work, output, esp, ext2, partuuid, *, replace=True):
    first = MIB
    root = first + esp.stat().st_size
    end = root + ext2.stat().st_size
    image = work / 'disk.img'
    with image.open('xb') as stream:
        stream.truncate(end + MIB)
    subprocess.run(['sgdisk', '-o', '-n', f'1:{first // 512}:{root // 512 - 1}', '-t', '1:ef00',
                    '-n', f'2:{root // 512}:{end // 512 - 1}', '-t', '2:8300',
                    '-u', f'2:{partuuid}', image], check=True, stdout=subprocess.DEVNULL)
    for volume, offset in ((esp, first), (ext2, root)):
        subprocess.run(['dd', f'if={volume}', f'of={image}', 'bs=1M', 'oflag=seek_bytes',
                        f'seek={offset}', 'conv=notrunc,sparse,fsync', 'status=none'], check=True)

    if output.is_symlink() or (output.exists() and not output.is_file()):
        raise ValueError('output must be a regular file')
    if replace:
        os.replace(image, output)
    else:
        image.chmod(0o600)
        os.link(image, output)  # Publish without replacing an existing root.
