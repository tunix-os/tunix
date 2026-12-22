#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (c) 2026 Tunix contributors

"""Prepare the hash-pinned Bash source without replacing an existing worktree."""
import argparse
import fcntl
import json
from pathlib import Path
import subprocess
import tarfile
import tempfile


# Keep legacy source preparation and recipe builds on the same checksum policy.
from port_sources import file_digest as digest, fetch_file as fetch


def prepare(build):
    root = Path(__file__).resolve().parent.parent
    manifest_path = root / "ports/bash/upstream.json"
    manifest = json.loads(manifest_path.read_text())
    identity = digest(manifest_path)
    ports = build.resolve() / "ports"
    ports.mkdir(parents=True, exist_ok=True)
    # Concurrent make invocations must not publish partially patched sources.
    with (ports / "bash-source.lock").open("w") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        destination = ports / f"bash-{manifest['version']}-tunix"
        stamp = destination / ".tunix-source-manifest"
        if destination.exists():
            if not stamp.is_file() or stamp.read_text().strip() != identity:
                raise RuntimeError(f"Unrecognized source tree: {destination}; preserve or move it")
            print(destination)
            return
        downloads = ports / "downloads"
        downloads.mkdir(exist_ok=True)
        archive = downloads / manifest["archive"].rsplit("/", 1)[-1]
        fetch(manifest["archive"], archive, manifest["sha256"])
        patches = []
        for entry in manifest["patches"]:
            patch = downloads / entry["name"]
            fetch(manifest["patch_base"] + entry["name"], patch, entry["sha256"])
            patches.append(patch)
        with tempfile.TemporaryDirectory(prefix="bash-source-", dir=ports) as staging:
            with tarfile.open(archive) as source:
                source.extractall(staging, filter="data")
            tree = Path(staging) / f"bash-{manifest['version']}"
            for patch in patches:
                subprocess.run(["patch", "--batch", "--forward", "-p0", "-i", str(patch)],
                               cwd=tree, check=True, stdout=subprocess.DEVNULL)
            (tree / stamp.name).write_text(identity + "\n")
            tree.rename(destination)
        print(destination)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--build-dir", type=Path, default=Path("build"))
    args = parser.parse_args()
    try:
        prepare(args.build_dir)
    except (OSError, ValueError, RuntimeError, subprocess.CalledProcessError, tarfile.TarError) as error:
        parser.exit(1, f"Bash source preparation failed: {error}\n")


if __name__ == "__main__":
    main()
