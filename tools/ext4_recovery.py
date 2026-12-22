#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Cut the actual Tunix journal writer between storage barriers. Replay with e2fsprogs."""
import argparse
from pathlib import Path
import struct
import subprocess


def replay(snapshot):
    """Only replay the journal and clean up orphans. Never allow repair to hide a bug."""
    for args in (["-p", "-E", "journal_only"], ["-fn"]):
        result = subprocess.run(["e2fsck", *args, snapshot], capture_output=True, text=True)
        if (result.returncode not in ((0, 1) if "-p" in args else (0,)) or
                "while recovering journal" in result.stderr):
            raise RuntimeError(result.stdout + result.stderr)


def read_file(snapshot, path):
    return subprocess.run(["debugfs", "-R", "cat " + path, snapshot],
                          check=True, capture_output=True).stdout


def powercuts(directory, test, block, scenario, check, milestones, start=0):
    """Replay every durable prefix and sample reorderings inside each fence.

    The C++ writer emits an empty record at every device fence and a numbered
    marker after each successful fsync. check() returns the recovered version
    index. No snapshot can go back before the last complete device fence or
    forward beyond changes already submitted by this stage.
    """
    directory.mkdir(parents=True, exist_ok=True)
    image = directory / "original"
    trace = directory / "writes"
    snapshot = directory / "crash.raw"
    with image.open("wb") as f:
        f.truncate(64 << 20)
    subprocess.run(["mkfs.ext4", "-Fq", "-b", str(block), "-O", "fast_commit", image], check=True)
    if scenario == "ordered":
        force_boundary(image, block)
    subprocess.run([test, image, scenario, trace], check=True)
    stage = cuts = actual = 0
    batch = []

    def cut(subset):
        nonlocal cuts
        cuts += 1
        subprocess.run(["cp", "--sparse=always", "--reflink=auto", image, snapshot], check=True)
        with snapshot.open("r+b") as stream:
            for offset, data in subset:
                stream.seek(offset)
                stream.write(data)
        try:
            replay(snapshot)
            version = check(snapshot)
            maximum = milestones[min(stage + 1, len(milestones) - 1)]
            assert actual <= version <= maximum, (actual, version, maximum)
            return version
        except Exception:
            print(f"failed at {directory}, cut {cuts}, stage {stage}", flush=True)
            raise

    with trace.open("rb") as records, image.open("r+b", buffering=0) as stream:
        while record := records.read(16):
            off, size = struct.unpack("<QQ", record)
            if size:
                payload = records.read(size)
                assert len(payload) == size
                batch.append((off, payload))
                continue
            if off:
                # Completed journal-data home writes can follow a durable
                # record. fsync does not make these later writes a fence.
                assert off == stage + 1
                if off == start:
                    actual = cut([])
                stage = off
                assert actual == milestones[stage], (stage, actual)
                continue
            if not batch:
                continue
            if stage >= start:
                if len(batch) > 1:
                    # Any subset of a device queue may have retired at power loss.
                    cut(batch[:1])
                    cut(batch[-1:])
                    cut(batch[1::2])
                actual = cut(batch)
            for offset, data in batch:
                stream.seek(offset)
                stream.write(data)
            batch.clear()
    if batch:
        # The fixture can stop right after an fsync with home I/O still
        # volatile. Durable content must be identical with or without it.
        for sample in ([], batch, batch[1::2]):
            assert cut(sample) == actual
    assert stage == len(milestones) - 1 and cuts >= 5
    snapshot.unlink()
    print(f"PASS: {scenario} {block}-byte JBD2, {cuts} power-loss cuts", flush=True)


def journal_block(image, block, index):
    """Resolve even a fragmented internal journal using the special inode."""
    return block * int(subprocess.check_output(
        ["debugfs", "-R", f"bmap <8> {index}", image], stderr=subprocess.DEVNULL))


def force_boundary(image, block, *, stale=True):
    """Select a legal but awkward clean head, with stale file data in the FC area."""
    offset = journal_block(image, block, 0)
    with image.open("r+b") as media:
        media.seek(offset)
        header = media.read(1024)
        assert header[:8] == bytes.fromhex("c03b399800000004")
        assert not int.from_bytes(header[28:32]) and not int.from_bytes(header[40:44]) & 24
        fc_start = int.from_bytes(header[16:20]) - (int.from_bytes(header[84:88]) or 256)
        media.seek(offset + 88)  # s_head in the clean, unchecksummed mke2fs journal
        media.write(struct.pack(">I", fc_start - 2))
        # Stale, incompatible HEAD in the next slot. A valid TAIL must
        # be enough to recover even with this prefix following the log.
        if stale:
            media.seek(journal_block(image, block, fc_start + 2))
            media.write(struct.pack("<HHII", 9, 8, 0xffffffff, 0))
        return offset, fc_start - 2


def exercise(directory, test, block, mode):
    data = b'\xc0\x3b\x39\x98' + bytes((i + 42) & 255 for i in range(4, 16 * block))
    first = data * 6
    versions = [b'', first, first + data[:block], first + data[:block] * 2]

    def check(snapshot):
        payload = read_file(snapshot, "/committed")
        assert payload in versions, len(payload)
        return versions.index(payload)

    powercuts(directory, test, block, mode, check, [0, 1, 2, 3, 3])


def journal_override(directory, test, block, mode):
    versions = [bytes([letter]) * block for letter in b'abcz']

    def check(snapshot):
        data = read_file(snapshot, '/logged')
        assert data in versions, len(data)
        return versions.index(data)

    powercuts(directory, test, block, 'override-' + mode, check, [0, 0, 1, 2, 3], start=1)


def recycle(directory, test, block, mode):
    """Reusing punched blocks must not expose another file in either direction."""
    before = b'A' * (9 * block)
    released = b'A' * block + bytes(6 * block) + b'A' * (2 * block)
    states = [(before, b''), (released, b''), (released, b'B' * (3 * block))]

    def check(snapshot):
        result = tuple(read_file(snapshot, "/" + name) for name in ("prior", "next"))
        assert result in states, [x[::block] for x in result]
        return states.index(result)

    powercuts(directory, test, block, 'reuse-' + mode, check, [0, 0, 2], start=1)


def install(directory, test, block, mode):
    """Directory replacement, hard links, xattr ownership and orphan ordering."""
    old, first = b'a' * block, b'b' * block
    complete = first + b'c' * block
    versions = [
        (old, first, first, b''),
        (old, complete, complete, b''),
        (complete, b'', complete, b''),
        (complete, b'', b'', complete),
        (complete, b'', b'', b''),
    ]

    def check(snapshot):
        names = ["/a/current", "/b/next", "/a/cache/alias", "/b/cache/alias"]
        result = tuple(read_file(snapshot, name) for name in names)
        assert result in versions, [x[::block] for x in result]
        version = versions.index(result)
        current = names[1 if version < 2 else 0]
        stat = subprocess.run(["debugfs", "-R", f"stat {current}", snapshot],
                              capture_output=True, text=True, check=True).stdout
        assert "system.posix_acl_access (660)" in stat and "0640" in stat
        assert f"Links: {1 if version == 4 else 2} " in stat
        return version

    powercuts(directory, test, block, 'install-' + mode, check, [0, 0, 1, 2, 3, 4], start=1)


def shrink(directory, test, block):
    """Stop after each committed batch of one shrink while another orphan exists."""
    directory.mkdir(parents=True, exist_ok=True)
    image = directory / 'disk.raw'
    trace = directory / 'writes'
    with image.open("wb") as f:
        f.truncate(64 << 20)
    subprocess.run(["mkfs.ext4", "-Fq", "-b", str(block), "-O", "fast_commit", image], check=True)
    subprocess.run([test, image, "shrink", trace], check=True)
    snapshot = directory / 'crash.raw'
    dest = directory / 'content'
    cuts = 0
    with trace.open('rb') as records, image.open('r+b', buffering=0) as stream:
        while record := records.read(16):
            off, size = struct.unpack('<QQ', record)
            if size:
                stream.seek(off)
                stream.write(records.read(size))
                continue
            if not off:
                continue
            subprocess.run(["cp", "--sparse=always", "--reflink=auto", image, snapshot], check=True)
            replay(snapshot)
            dest.unlink(missing_ok=True)
            subprocess.run(["debugfs", "-R", f"dump /shrinking {dest}", snapshot],
                           check=True, capture_output=True)
            assert dest.read_bytes() == b'z' * (64 * block if off == 1 else 3 * block + 37)
            cuts += 1
    assert cuts > 7
    snapshot.unlink()
    print(f'PASS: {block}-byte truncate and orphan cleanup, {cuts} cuts', flush=True)


def orphan_overflow(directory, test, block):
    """Recover a full orphan file and legacy chain, including reused slots."""
    directory.mkdir(parents=True, exist_ok=True)
    image = directory / 'disk.raw'
    with image.open('wb') as stream:
        stream.truncate(64 << 20)
    subprocess.run(['mkfs.ext4', '-Fq', '-b', str(block), '-O', 'fast_commit,orphan_file',
                    '-E', 'orphan_file_size=2', image], check=True)

    def free_inodes():
        with image.open('rb') as stream:
            stream.seek(1024 + 16)
            return struct.unpack('<I', stream.read(4))[0]

    initial = free_inodes()
    subprocess.run([test, image, 'orphan-overflow'], check=True)
    assert free_inodes() < initial
    replay(image)
    assert free_inodes() == initial
    print(f'PASS: {block}-byte orphan file, overflow list, reuse and crash cleanup', flush=True)


def conversion(directory, test, block):
    directory.mkdir(parents=True, exist_ok=True)
    image = directory / 'disk.raw'
    content = directory / 'content'
    content.unlink(missing_ok=True)
    with image.open("wb") as f:
        f.truncate(64 << 20)
    subprocess.run(["mkfs.ext4", "-Fq", "-b", str(block), "-O", "fast_commit", image], check=True)
    commands = directory / "commands"
    commands.write_text("write /dev/null allocation\nfallocate /allocation 0 15\n"
                        f"set_inode_field /allocation size {16 * block}\n")
    subprocess.run(["debugfs", "-w", "-f", commands, image], check=True, capture_output=True)
    subprocess.run(["e2fsck", "-fn", image], check=True, capture_output=True)
    subprocess.run([test, image, "conversion"], check=True)
    replay(image)
    subprocess.run(["debugfs", "-R", f"dump /allocation {content}", image],
                   check=True, capture_output=True)
    assert content.read_bytes() == bytes(3 * block + 17) + b'x' * (block - 34) + bytes(12 * block + 17)
    print(f'PASS: {block}-byte extent conversion crash replay', flush=True)


def fast_ranges(directory, test, block):
    """Leave an uncheckpointed, coalesced FC record for either independent reader."""
    directory.mkdir(parents=True, exist_ok=True)
    image = directory / f'fast-ranges-{block}.raw'
    image.unlink(missing_ok=True)
    with image.open("xb") as f:
        f.truncate(64 << 20)
    subprocess.run(["mkfs.ext4", "-Fq", "-b", str(block), "-O", "fast_commit", image], check=True)
    subprocess.run([test, image, "fast-ranges"], check=True)
    data = b''.join(bytes([0xaa if not n else 0 if n == 256 else n % 251]) * block
                    for n in range(512))
    return image, data


def group_payload(block, version):
    return b''.join(bytes([1 + i + n * 40]) * block
                    for i in range(40) for n in range(version)
                    if not ((n == 2 and i) or (n == 3 and not i)))


def group_cuts(directory, test, block):
    """Both first and subsequent multi-block records must appear atomically."""
    versions = [group_payload(block, version) for version in range(5)]

    def check(snapshot):
        target = directory / 'replay'
        target.mkdir(exist_ok=True)
        for file in target.glob('part-*'):
            file.unlink()
        subprocess.run(['debugfs', '-R', f'rdump / {target}', snapshot],
                       check=True, capture_output=True)
        payload = b''.join((target / f'part-{i:02}').read_bytes() for i in range(40))
        assert payload in versions, len(payload)
        return versions.index(payload)

    powercuts(directory, test, block, 'fast-group', check, [0, 0, 1, 2, 3, 4], start=1)


def replay_ranges(directory, test, block):
    image, data = fast_ranges(directory, test, block)
    replay(image)
    assert read_file(image, "/committed") == data
    print(f"PASS: {block}-byte coalesced fast-commit replay", flush=True)
    subprocess.run(["mkfs.ext4", "-Fq", "-b", str(block), "-O", "fast_commit", image], check=True)
    subprocess.run([test, image, "interleaved"], check=True)
    replay(image)
    for name, values in [("tree", [1, 0, 2, 0, 3, 0, 4, 0, 5, 6, 8, 10, 12]),
                         ("peer", [7, 9, 11, 13])]:
        assert read_file(image, "/" + name) == b"".join(bytes([n]) * block for n in values)
    print(f"PASS: {block}-byte interleaved external-tree journal replay", flush=True)


def rollover(directory, test, block):
    directory.mkdir(parents=True, exist_ok=True)
    image = directory / 'disk.raw'
    dest = directory / 'content'
    for slots, mode in [(2, "fast-none"), (3, "fast-one")]:
        image.unlink(missing_ok=True)
        with image.open("xb") as f:
            f.truncate(64 << 20)
        length = slots * block // 1024
        subprocess.run(["mkfs.ext4", "-Fq", "-b", str(block), "-O", "fast_commit",
                        "-J", f"size=4,fast_commit_size={length}", image], check=True)
        subprocess.run([test, image, mode], check=True)
        replay(image)
        expected = bytes(block).join(bytes([i + 1]) * block for i in range(32))
        assert read_file(image, "/sparse") == expected
        print(f"PASS: {slots}-block fast area, {block}-byte fragmented file", flush=True)
    for mode, count in [('fast-wrap', 700), ('full-wrap', 2600)]:
        image.unlink(missing_ok=True)
        with image.open("xb") as f:
            f.truncate(64 << 20)
        subprocess.run(["mkfs.ext4", "-Fq", "-b", str(block), "-O", "fast_commit",
                        "-J", "size=4", image], check=True)
        if mode == 'fast-wrap':
            subprocess.run([test, image, "failures"], check=True)
        subprocess.run([test, image, mode], check=True)
        replay(image)
        dest.unlink(missing_ok=True)
        subprocess.run(["debugfs", "-R", f"dump /wrap {dest}", image],
                       check=True, capture_output=True)
        with dest.open("rb") as f:
            for i in range(count):
                assert f.read(block) == bytes([i % 251]) * block, (block, mode, i)
            assert not f.read(1)
        print(f'PASS: {mode} {block}-byte fsync contents', flush=True)


if __name__ == '__main__':
    parser = argparse.ArgumentParser()
    parser.add_argument("directory", type=Path)
    parser.add_argument("--test", required=True, type=Path)
    args = parser.parse_args()
    for block in [1024, 4096, 2048]:
        group_cuts(args.directory / f'{block}-group', args.test, block)
        conversion(args.directory / f'{block}-conversion', args.test, block)
        replay_ranges(args.directory / f'{block}-ranges', args.test, block)
        rollover(args.directory / f'{block}-rollover', args.test, block)
        orphan_overflow(args.directory / f'{block}-overflow', args.test, block)
        shrink(args.directory / f'{block}-shrink', args.test, block)
        for mode in ['ordered', 'journal', 'writeback']:
            if mode != 'journal':
                journal_override(args.directory / f"{block}-{mode}-flag", args.test, block, mode)
            exercise(args.directory / f"{block}-{mode}", args.test, block, mode)
            recycle(args.directory / f"{block}-{mode}-reuse", args.test, block, mode)
            install(args.directory / f"{block}-{mode}-install", args.test, block, mode)
