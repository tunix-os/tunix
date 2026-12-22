# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Independent host-codec interoperability fixtures; never run target programs."""
import bz2
import gzip
import io
import lzma
import subprocess
import tarfile


PAYLOAD = bytes((i * 31 + i // 257) % 251 for i in range(65536))


def prepare(directory):
    """Populate only a disposable root overlay, preserving package manifests."""
    directory.mkdir(parents=True)
    (directory / 'reference').write_bytes(PAYLOAD * 16)
    raw = io.BytesIO()
    with tarfile.open(fileobj=raw, mode='w', format=tarfile.PAX_FORMAT) as archive:
        for name in ('host source', 'host source/sub'):
            item = tarfile.TarInfo(name)
            item.type = tarfile.DIRTYPE
            item.mode = 0o750
            item.mtime = 1577934245
            archive.addfile(item)
        item = tarfile.TarInfo('host source/sub/space file')
        item.mode = 0o640
        item.mtime = 1577934245
        item.size = 16 * len(PAYLOAD)
        archive.addfile(item, io.BytesIO(PAYLOAD * 16))
        item = tarfile.TarInfo('host source/hard')
        item.type = tarfile.LNKTYPE
        item.linkname = 'host source/sub/space file'
        archive.addfile(item)
        item = tarfile.TarInfo('host source/soft')
        item.type = tarfile.SYMTYPE
        item.linkname = 'sub/space file'
        archive.addfile(item)
    data = raw.getvalue()
    (directory / 'host.tar').write_bytes(data)
    (directory / 'host.tar.gz').write_bytes(gzip.compress(data, mtime=0))
    (directory / 'host.tar.bz2').write_bytes(bz2.compress(data))
    (directory / 'host.tar.xz').write_bytes(lzma.compress(data))


def verify(filesystem):
    """Decode guest-written archives with the host's independent libraries."""
    for suffix in ('', '.gz', '.bz2', '.xz'):
        name = '/home/wave3-test/archive.tar' + suffix
        data = subprocess.run(['debugfs', '-R', 'cat ' + name, str(filesystem)],
                              capture_output=True, check=True).stdout
        # extractfile returns bytes; no archive name is ever installed on Linux.
        with tarfile.open(fileobj=io.BytesIO(data), mode='r:*') as archive:
            a = archive.getmember('source/sub/space file')
            b = archive.getmember('source/hard')
            assert a.islnk() != b.islnk(), 'hard-link relationship was not archived'
            assert a.mode == 0o640 and a.mtime == 1577934245
            assert archive.extractfile(a).read() == b'archive payload\n'
            assert archive.extractfile(b).read() == b'archive payload\n'
            soft = archive.getmember('source/soft')
            assert soft.issym() and soft.linkname == 'sub/space file'
            assert archive.extractfile('source/binary').read() == PAYLOAD * 128
    print('PASS: guest tar/gzip/bzip2/xz archives independently decoded and verified on Linux')
