#!/usr/bin/env python3
"""Remove artifacts only within the repository's build directory."""
from pathlib import Path
import shutil
import sys

repo = Path(__file__).resolve().parent.parent
target = Path(sys.argv[1])
resolved = target.resolve()
build = repo / "build"
if resolved != build and build not in resolved.parents:
    raise SystemExit("Refusing to clean outside the repository build/ directory")
if target.is_symlink():
    target.unlink()
elif target.exists():
    shutil.rmtree(target)
