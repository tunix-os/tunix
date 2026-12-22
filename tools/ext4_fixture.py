#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Ext4 cross-implementation tests. Only operate on disposable regular files."""
import argparse
from pathlib import Path
import struct
import subprocess
from ext2_fixture import volume, run

def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("directory", type=Path)
    parser.add_argument("--test", required=True, type=Path)
    args = parser.parse_args()
    for block, inode, features in [
            (1024, 256, ''), (2048, 256, ''), (4096, 256, ''),
            (1024, 512, 'sparse_super2'), (4096, 4096, 'fast_commit'),
            (4096, 256, 'fast_commit'), (1024, 128, '^64bit,^metadata_csum_seed'),
            (4096, 256, '^orphan_file,^metadata_csum_seed,^metadata_csum,^64bit'),
            (1024, 256, '^metadata_csum_seed,^metadata_csum,uninit_bg'),
            (1024, 256, '^resize_inode,meta_bg,fast_commit,large_dir'),
            (2048, 256, '^resize_inode,meta_bg,sparse_super2'),
            (4096, 256, '^has_journal,stable_inodes')]:
        directory = args.directory / f'{block}-{inode}-{features or "default"}'
        image = volume(directory, block=block, inode_bytes=inode, indexed=True,
                       ext4_features=features, blocks_per_group=512 if 'meta_bg' in features else None)
        # Guarantee a fragmented, external extent block even on small images.
        script = directory / "fragment.commands"
        # Only the disposable images receive synthetic Linux capability records.
        cap = directory / "capability"
        cap.write_bytes(struct.pack("<IIIII", 0x02000000, 0, 0, 0, 0))
        script.write_text("write /dev/null fragment\nea_set /acl user.host origin\n" +
                          "".join(f"ea_set -f {cap} /{name} security.capability\n"
                                  for name in ("acl", "program", "records", "empty")) +
                          "ea_set /program security.selinux fixture-label\n" +
                          "".join(f"fallocate /fragment {i} {i}\n" for i in range(0, 64, 2)) +
                          f"set_inode_field /fragment size {block * 64}\n")
        run("debugfs", "-w", "-f", str(script), str(image))
        run("e2fsck", "-fn", str(image))
        print(directory, flush=True)
        subprocess.run([args.test, image], check=True)
        for name in ("acl", "program", "records", "empty"):
            attrs = run("debugfs", "-R", f"ea_list /{name}", image)
            if b"security.capability" in attrs or (name == "program" and b"security.selinux" not in attrs):
                raise RuntimeError(f"unexpected security attributes on /{name}: {attrs}")
        for name, expected in [("host", b"origin"), ("keep", b"unrelated attribute value " * 8), ("binary", bytes(range(251)) * 2)]:
            result = directory / name
            result.unlink(missing_ok=True)
            run("debugfs", "-R", f"ea_get -f {result} /acl user.{name}", image)
            if result.read_bytes() != expected:
                raise RuntimeError(f"external reader disagrees about user.{name}")
        subprocess.run(["e2fsck", "-fn", str(image)], check=True)

if __name__ == "__main__":
    main()
