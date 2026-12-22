# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Native scoped-storage admission on disposable VM disks only."""
import re
import struct
import uuid
import zlib
import time
from terminal_fixture import Keyboard, has_shell_prompt


def exercise(qmp, serial, disks, root_fs):
    start = serial.stat().st_size
    Keyboard(qmp).type_text('/usr/bin/storage-smoke\n')
    deadline = time.monotonic() + 45
    while time.monotonic() < deadline:
        observed = re.sub(rb'\x1b\[[0-9;]*m', b'', serial.read_bytes()[start:]).decode(errors='replace')
        if 'Storage failure' in observed or '[panic]' in observed:
            raise RuntimeError(observed)
        if 'Storage scoped descriptors, live probes, planning, exclusivity, commit and stale references passed' in observed and has_shell_prompt(observed):
            assert 'Storage broker served 64 concurrent conversations passed' in observed
            assert 'Storage broker restarted with eight configured workers passed' in observed
            print('PASS: native scoped-storage descriptor/commit fixture')
            # Both the image-file and native broker adapters execute upstream tools.
            keyboard = Keyboard(qmp)
            def command(value, marker):
                offset = serial.stat().st_size
                keyboard.type_text(value + '\n')
                end = time.monotonic() + 30
                while time.monotonic() < end:
                    output = re.sub(rb'\x1b\[[0-9;]*m', b'', serial.read_bytes()[offset:]).decode(errors='replace')
                    if (re.search(r'(?:^|\n)' + re.escape(marker) + r'\r?\n', output) if marker.startswith('native-') else marker in output) and has_shell_prompt(output): return output
                    time.sleep(.03)
                raise RuntimeError('Native util-linux timeout: ' + output)
            observed += command('/usr/sbin/fdisk -l tunix:disk1', 'Disklabel type: dos')
            observed += command("printf 'label: gpt\\n,8M,L\\n' | /usr/sbin/sfdisk --wipe never --wipe-partitions never tunix:disk1 && echo native-commit-passed", 'native-commit-passed')
            observed += command('/usr/sbin/fdisk -l tunix:disk1', 'Disklabel type: gpt')
            observed += command('/usr/sbin/blkid -p -s PTTYPE -o value tunix:disk1', 'gpt')
            observed += command('/usr/sbin/blkid -p -s TYPE -o value tunix:disk0p1', root_fs)
            if disks > 16:
                observed += command(f'/usr/sbin/fdisk -l tunix:disk{disks - 1} && echo native-many-disks-passed',
                                    'native-many-disks-passed')
                print(f'PASS: native broker granted access to disk{disks - 1} of {disks}')
            offset = serial.stat().st_size
            keyboard.type_text('/usr/sbin/cfdisk tunix:disk1\n')
            end = time.monotonic() + 20
            while time.monotonic() < end:
                if b'Linux filesystem' in serial.read_bytes()[offset:]: break
                time.sleep(.03)
            else: raise RuntimeError('Native cfdisk did not show the partition')
            keyboard.type_text('W')
            confirmation = time.monotonic() + 10
            while time.monotonic() < confirmation:
                if b'Are you sure' in serial.read_bytes()[offset:]: break
                time.sleep(.03)
            else: raise RuntimeError('Native cfdisk write confirmation missing')
            keyboard.type_text('yes\n')
            confirmed = time.monotonic() + 10
            while time.monotonic() < confirmed:
                output = serial.read_bytes()[offset:]
                if b'Failed to write disklabel' in output: raise RuntimeError('Native cfdisk commit failed')
                if b'The partition table has been altered' in output: break
                time.sleep(.03)
            else: raise RuntimeError('Native cfdisk commit completion missing')
            keyboard.key('q')
            command('echo native-cfdisk-passed', 'native-cfdisk-passed')
            # Check the public view after the broker's final write. The
            # inventory must include even blank media and the GPT link must
            # resolve to the same lifetime as the numbered partition.
            inventory = command('devctl settle && devctl list disk', f' disk /dev/disk{disks - 1} ')
            found = re.findall(r'\b\d+ disk /dev/disk(\d+) ', inventory)
            assert sorted(map(int, found)) == list(range(disks)), inventory
            volume = command('devctl info /dev/disk1p1', 'PARTUUID=')
            identifier = re.search(r'PARTUUID=([0-9a-f-]{36})', volume)
            assert identifier, volume
            link = command('devctl info /dev/disk/by-partuuid/' + identifier[1], 'PARTUUID=')
            node = re.search(r'\b\d+ partition /dev/disk1p1 ', volume)
            assert node and node[0] in link, link
            print(f'PASS: devctl enumerated {disks} disks and resolved the edited GPT partition')
            print('PASS: native fdisk/cfdisk inspect and staged sfdisk GPT commit')
            return observed
        time.sleep(.03)
    raise RuntimeError('Storage fixture timeout: ' + observed)


def verify(path, serial):
    with path.open('rb') as disk:
        mbr = disk.read(512)
        assert mbr[510:512] == b'\x55\xaa' and mbr[450] == 0xee
        assert mbr[:440] == bytes(440)
        disk.seek(0, 2)
        sectors = disk.tell() // 512
        tables, guids = [], []
        for current, backup, table_lba in ((1, sectors - 1, 2),
                                          (sectors - 1, 1, sectors - 33)):
            disk.seek(current * 512)
            header = bytearray(disk.read(512))
            assert header[:8] == b'EFI PART'
            size, crc = struct.unpack_from('<II', header, 12)
            assert 92 <= size <= 512
            struct.pack_into('<I', header, 16, 0)
            assert zlib.crc32(header[:size]) == crc
            assert struct.unpack_from('<QQ', header, 24) == (current, backup)
            assert struct.unpack_from('<QII', header, 72) == (table_lba, 128, 128)
            guids.append(header[56:72])
            disk.seek(table_lba * 512)
            table = disk.read(16384)
            assert len(table) == 16384 and zlib.crc32(table) == struct.unpack_from('<I', header, 88)[0]
            assert struct.unpack_from('<QQ', table, 32) == (2048, 2048 + 16384 - 1)
            tables.append(table)
        assert tables[0] == tables[1] and guids[0] == guids[1]
        expected = str(uuid.UUID(bytes_le=tables[0][16:32]))
        assert f'PARTUUID={expected}' in serial.read_text(errors='replace').splitlines()
        disk.seek(2048 * 512)
        assert disk.read(20) == b'scoped storage data\n'
    print('PASS: host verified exact scoped metadata and partition-relative persistent bytes')
